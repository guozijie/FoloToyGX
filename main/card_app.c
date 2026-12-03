// main/card_app.c —— 证件卡应用:自主设计的卡片式主界面。
//
// 设计规范(参考设计工程原则,全部数值为刻意选择):
//   - 层级:时间 24px 主文本;日期 16px 次级;名片/动作/提示 16px;
//     次级信息用 text_dim 弱化,主信息用 text 高对比。
//   - 颜色:全界面一个强调色 accent;语义色仅 绿(在线/成功)/红(低电/错误)。
//   - 动画:仅页面进入 200ms 淡入(UI<300ms);UP/DOWN 焦点切换为高频
//     操作,即时切换不加动画。
//   - 间距:4px 网格;圆角体系:卡片 16 / 按钮 12 / 头像圆 32。
//
// 页面与交互(派生应用自定义,区别于基线 demo 菜单):
//   主页     UP/DOWN = 切换底部动作焦点(相册/其它);OK = 进入;OK 长按 = 硬件维护菜单
//   相册     UP/DOWN = 上一幅/下一幅;OK = 下一幅;OK 长按 = 返回主页
//   其它     UP/DOWN = 列表项(收款码/个人设置/连接WiFi);OK = 进入;OK 长按 = 返回主页
//   收款码   显示上传的微信收款码(qrdata 分区);OK 长按 = 返回主页
//   个人设置 头像预览 + 昵称/说明展示;OK = 循环切换头像(即时存 NVS);
//            OK 长按 = 返回主页;文字(昵称/说明)在手机配置页编辑(网页
//            POST /profile 写 NVS 后置脏标记,本模块 1s tick 内自动刷新)
//   连接WiFi 进入 SoftAP 配网模式(热点 FoloToy-xxxx,配置页 192.168.4.1);
//            OK = 启动/重启配网;OK 长按 = 退出配网并返回主页
//
// 时间来源契约(全自动,无人工设置):Wi-Fi 联网后 SNTP 每小时校准;
// 配网页保存凭据或小程序/网页连接后,联网即校准。见 card_time.h。
#include "card_app.h"

#include "card_net.h"
#include "card_prov.h"
#include "card_time.h"
#include "bsp_battery.h"
#include "bsp_display.h"
#include "lvgl.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <stdio.h>
#include <string.h>

static const char *TAG = "card_app";

// ---------------------------------------------------------------------------
// 设计令牌(见文件头设计规范)
// ---------------------------------------------------------------------------
#define C_BG         0x0D1420 // 屏幕底:深海军蓝
#define C_SURFACE    0x1A2436 // 卡片/按钮表面
#define C_SURFACE_HI 0x243450 // 选中态表面
#define C_ACCENT     0x5EC8F8 // 唯一强调色:天蓝
#define C_OK         0x4ADE80 // 语义绿:在线/成功
#define C_DANGER     0xFF6B6B // 语义红:低电/错误
#define C_TEXT       0xF2F6FA // 主文本
#define C_TEXT_DIM   0x8FA3BD // 次级文本
#define C_BORDER     0x2A3A55 // 未选中描边

// 应用子集字体(assets/fonts 生成,见 CMakeLists)。
LV_FONT_DECLARE(app_font_16);
LV_FONT_DECLARE(app_font_24);

// ---------------------------------------------------------------------------
// 文案(全部固定文本在此集中定义,便于字形覆盖检查)
// ---------------------------------------------------------------------------
#define CARD_NAME_DEFAULT    "旅行者"
#define CARD_STATUS_DEFAULT  "在线"
#define CARD_MSG_DEFAULT     "你好呀，今天也要开心哦！"
#define HINT_HOME            "长按OK 维护"
#define HINT_UNPROV          "未配网：其它-连接WiFi"
#define HINT_ALBUM           "UP/DOWN 切换"
#define HINT_BACK            "长按OK 返回"
#define LABEL_ALBUM          "相册"
#define LABEL_MORE           "其它"
#define LABEL_QR             "收款码"
#define LABEL_WIFI           "连接WiFi"
#define LABEL_PROFILE        "个人设置"
#define LABEL_PROFILE_AVATAR "换个头像"
#define LABEL_PROFILE_HINT   "文字在手机配置页编辑"
#define LABEL_PROFILE_CUR    "头像: "
#define LABEL_QR_EMPTY       "请在配置页上传收款码"
#define WIFI_LINE_URL        "手机连接后访问"
#define WIFI_LINE_ADDR       "192.168.4.1"
#define WIFI_STATE_ON        "热点: 开启"
#define WIFI_STATE_OFF       "热点: 关闭"
#define WIFI_LINE_APNAME     "名称: "
#define WIFI_LINE_STACNT     "已连设备: "
#define WIFI_LINE_STA0       "0 (无设备连接)"
#define LABEL_AP_OPEN        "打开热点"
#define LABEL_AP_CLOSE       "关闭热点"
#define WIFI_HINT            "OK 执行 长按返回"

static const char *const WEEKDAY_TEXTS[7] = {
    "周日", "周一", "周二", "周三", "周四", "周五", "周六",
};

// 相册:自绘小图(无外部图片资产,避免二进制依赖)
#define ALBUM_COUNT 3
static const char *const ALBUM_TITLES[ALBUM_COUNT] = { "日出", "月夜", "心跳" };

// 固定文本全集,用于启动时字形覆盖自检(见 docs/development/engineering/lvgl-chinese-fonts.md)
static const char *const CARD_TEXTS[] = {
    CARD_NAME_DEFAULT, CARD_STATUS_DEFAULT, CARD_MSG_DEFAULT,
    HINT_HOME, HINT_UNPROV, HINT_ALBUM, HINT_BACK,
    LABEL_ALBUM, LABEL_MORE, LABEL_QR, LABEL_WIFI,
    LABEL_PROFILE, LABEL_PROFILE_AVATAR, LABEL_PROFILE_HINT, LABEL_PROFILE_CUR,
    LABEL_QR_EMPTY, WIFI_LINE_URL, WIFI_LINE_ADDR,
    WIFI_STATE_ON, WIFI_STATE_OFF,
    WIFI_LINE_APNAME, WIFI_LINE_STACNT, WIFI_LINE_STA0,
    LABEL_AP_OPEN, LABEL_AP_CLOSE, WIFI_HINT,
    WEEKDAY_TEXTS[0], WEEKDAY_TEXTS[1], WEEKDAY_TEXTS[2], WEEKDAY_TEXTS[3],
    WEEKDAY_TEXTS[4], WEEKDAY_TEXTS[5], WEEKDAY_TEXTS[6],
    ALBUM_TITLES[0], ALBUM_TITLES[1], ALBUM_TITLES[2],
};

// ---------------------------------------------------------------------------
// 应用状态
// ---------------------------------------------------------------------------
#define QR_WIDTH 120
#define QR_BLOB_SIZE (QR_WIDTH * QR_HEIGHT * 2)
#define QR_HEIGHT 120

typedef enum {
    PAGE_HOME = 0,
    PAGE_ALBUM,
    PAGE_LIST,
    PAGE_QR,
    PAGE_PROFILE,
    PAGE_WIFI,
} card_page_t;

typedef struct {
    // NVS 文案(启动时读取,配网网页保存后经脏标记在 tick 内重载)
    char name[32];
    char status[24];
    char msg[64];

    // 页面状态
    card_page_t page;
    lv_obj_t *scr;
    lv_obj_t *time_label;    // 主页时间
    lv_obj_t *date_label;    // 主页日期(2027年01月01日(星期五))
    lv_obj_t *battery_icon;  // 电量符号(montserrat)
    lv_obj_t *battery_text;  // 电量百分比
    lv_obj_t *wifi_icon;     // 联网状态符号(montserrat)
    lv_obj_t *focus_btn[2];  // 主页动作按钮(相册/其它)
    int focus;               // 主页动作焦点 0=相册 1=其它

    lv_obj_t *name_label;    // 名片昵称(主页)或个人设置页昵称,tick 刷新用
    lv_obj_t *msg_label;     // 名片留言(主页)或个人设置页说明,tick 刷新用
    int avatar;              // 头像预设序号(NVS "avatar" 键,0..CARD_AVATAR_COUNT-1)
    volatile bool profile_dirty; // 网页保存个人信息后置位(httpd 线程写,tick 清)

    lv_obj_t *album_art;     // 相册画板容器
    int album_index;
    lv_obj_t *album_caption;
    lv_obj_t *album_index_label;

    lv_obj_t *list_rows[3];  // 其它列表项(收款码/个人设置/连接WiFi)
    int list_focus;
    lv_obj_t *ap_btn[2];     // 配网页:打开/关闭热点按钮
    int ap_focus;            // 0=打开 1=关闭

    lv_obj_t *profile_avatar;    // 个人设置页头像预览容器
    lv_obj_t *profile_av_caption;// 个人设置页头像名称(头像: xx)

    lv_obj_t *qr_image;      // 收款码图
    // 二进制收款码存于 qrdata 分区(见 partitions.csv),显示用
    // esp_partition_mmap 零堆占用——原 NVS blob+malloc 方案在配网后
    // 堆不足以分配 28.8KB 连续内存,导致二维码页二次进入显示为空
    esp_partition_mmap_handle_t qr_map;
    const void *qr_mapped;   // 分区映射基址(页面生命周期内持有)
    bool qr_mapped_ok;
    lv_image_dsc_t qr_dsc;

    lv_obj_t *wifi_lines[5]; // 配网页状态行(0..4,含当前 Wi-Fi 行)
    lv_timer_t *saved_timer;

    lv_timer_t *tick_timer;  // 1s 周期:时钟+电量+联网状态
} card_state_t;

static card_state_t s_card;
static void (*s_menu_launcher)(void);
static bool s_menu_request;

void card_app_set_menu_launcher(void (*launcher)(void)) { s_menu_launcher = launcher; }

bool card_app_take_menu_request(void) {
    bool r = s_menu_request;
    s_menu_request = false;
    return r;
}

// ---------------------------------------------------------------------------
// 字形覆盖自检:启动时逐字符检查固定文案,缺失记录 U+XXXX。
// 该检查覆盖字体资产层;渲染结果仍需真机确认。
// ---------------------------------------------------------------------------
static bool font_has_glyph(const lv_font_t *font, uint32_t cp) {
    if (font == NULL) return false;
    lv_font_glyph_dsc_t g;
    return lv_font_get_glyph_dsc(font, &g, cp, 0) && !g.is_placeholder;
}

static void font_check_text(const lv_font_t *font, const char *text) {
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        uint32_t cp = 0;
        int len = 1;
        if (*p < 0x80) {
            cp = *p;
        } else if ((*p & 0xE0) == 0xC0) {
            cp = *p & 0x1F; len = 2;
        } else if ((*p & 0xF0) == 0xE0) {
            cp = *p & 0x0F; len = 3;
        } else {
            cp = *p & 0x07; len = 4;
        }
        for (int i = 1; i < len && (p[i] & 0xC0) == 0x80; i++) {
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        p += len;
        if (cp == '\n' || cp == 0) continue;
        if (!font_has_glyph(font, cp)) {
            ESP_LOGW(TAG, "字形缺失: U+%04lX in %u-px font", (unsigned long)cp,
                     (unsigned)font->line_height);
        }
    }
}

static void card_fonts_selfcheck(void) {
    for (size_t i = 0; i < sizeof(CARD_TEXTS) / sizeof(CARD_TEXTS[0]); i++) {
        font_check_text(&app_font_16, CARD_TEXTS[i]);
        font_check_text(&app_font_24, CARD_TEXTS[i]);
    }
}

// ---------------------------------------------------------------------------
// NVS:文案
// ---------------------------------------------------------------------------
static void load_texts_from_nvs(void) {
    strlcpy(s_card.name, CARD_NAME_DEFAULT, sizeof(s_card.name));
    strlcpy(s_card.status, CARD_STATUS_DEFAULT, sizeof(s_card.status));
    strlcpy(s_card.msg, CARD_MSG_DEFAULT, sizeof(s_card.msg));
    s_card.avatar = 0;

    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READONLY, &h) != ESP_OK) return;
    size_t len = sizeof(s_card.name);
    nvs_get_str(h, "name", s_card.name, &len);
    len = sizeof(s_card.status);
    nvs_get_str(h, "status", s_card.status, &len);
    len = sizeof(s_card.msg);
    nvs_get_str(h, "msg", s_card.msg, &len);
    uint8_t av = 0;
    if (nvs_get_u8(h, "avatar", &av) == ESP_OK &&
        av < CARD_AVATAR_COUNT) {
        s_card.avatar = av;
    }
    nvs_close(h);
}

// ---------------------------------------------------------------------------
// 头像预设:6 款几何风格(无图片资产,纯 make_card 自绘,规避数据指针生命周期)。
// 序号存 NVS "avatar";网页下拉与设备端循环切换共用此清单。
// ---------------------------------------------------------------------------
#define AV(s, pct) ((s) * (pct) / 100) // 按容器边长的百分比取整

// 前置声明:头像绘制依赖 make_card(定义在下方公共构件区)。
static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h,
                           int radius, uint32_t bg, uint32_t border);

static const uint32_t AVATAR_BGS[CARD_AVATAR_COUNT] = {
    0x243450, // 人形:深蓝底
    0x5EC8F8, // 星形:天蓝底
    0xFFD928, // 太阳:明黄底
    0x4ADE80, // 叶芽:草绿底
    0xFF6B6B, // 爱心:红底
    0xF2F6FA, // 月亮:月白底
};

static const char *const AVATAR_NAMES[CARD_AVATAR_COUNT] = {
    "人形", "星形", "太阳", "叶芽", "爱心", "月亮",
};

// 在圆形底容器内绘制第 index 款图案。所有图形均完整落在容器边界内
// (LVGL 子对象默认不裁剪到父形状,越界会画出圆形容器外)。
static void draw_avatar_motif(lv_obj_t *box, int index, int s) {
    switch (index) {
    case 0: { // 人形:头 + 肩(默认款)
        lv_obj_t *head = make_card(box, AV(s, 34), AV(s, 22), AV(s, 31),
                                   AV(s, 31), LV_RADIUS_CIRCLE,
                                   C_TEXT_DIM, C_TEXT_DIM);
        (void)head;
        lv_obj_t *body = make_card(box, AV(s, 22), AV(s, 59), AV(s, 56),
                                   AV(s, 25), 8, C_TEXT_DIM, C_TEXT_DIM);
        (void)body;
        break;
    }
    case 1: { // 星形:四芒十字
        uint32_t fg = 0xFFFFFF;
        lv_obj_t *v = make_card(box, AV(s, 46), AV(s, 18), AV(s, 8),
                                AV(s, 64), 4, fg, fg);
        (void)v;
        lv_obj_t *h = make_card(box, AV(s, 18), AV(s, 46), AV(s, 64),
                                AV(s, 8), 4, fg, fg);
        (void)h;
        lv_obj_t *c = make_card(box, AV(s, 40), AV(s, 40), AV(s, 20),
                                AV(s, 20), LV_RADIUS_CIRCLE, fg, fg);
        (void)c;
        break;
    }
    case 2: { // 太阳:圆核 + 环形光点
        uint32_t fg = 0xFFFFFF;
        lv_obj_t *core = make_card(box, AV(s, 32), AV(s, 32), AV(s, 36),
                                   AV(s, 36), LV_RADIUS_CIRCLE, fg, fg);
        (void)core;
        static const int dots[8][2] = { // 环形均布(百分比坐标)
            { 50, 10 }, { 84, 24 }, { 90, 50 }, { 78, 82 },
            { 50, 90 }, { 22, 82 }, { 10, 50 }, { 16, 24 },
        };
        for (int i = 0; i < 8; i++) {
            int d = AV(s, 8);
            lv_obj_t *ray = make_card(box, AV(s, dots[i][0]) - d / 2,
                                      AV(s, dots[i][1]) - d / 2, d, d,
                                      LV_RADIUS_CIRCLE, fg, fg);
            (void)ray;
        }
        break;
    }
    case 3: { // 叶芽:茎 + 两片叶
        uint32_t fg = 0xFFFFFF;
        lv_obj_t *stem = make_card(box, AV(s, 47), AV(s, 35), AV(s, 6),
                                   AV(s, 42), 3, fg, fg);
        (void)stem;
        lv_obj_t *leaf_l = make_card(box, AV(s, 16), AV(s, 26), AV(s, 26),
                                     AV(s, 26), LV_RADIUS_CIRCLE, fg, fg);
        (void)leaf_l;
        lv_obj_t *leaf_r = make_card(box, AV(s, 58), AV(s, 20), AV(s, 26),
                                     AV(s, 26), LV_RADIUS_CIRCLE, fg, fg);
        (void)leaf_r;
        break;
    }
    case 4: { // 爱心:双圆 + 45° 旋转方块
        uint32_t fg = 0xFFFFFF;
        lv_obj_t *l = make_card(box, AV(s, 18), AV(s, 24), AV(s, 28),
                                AV(s, 28), LV_RADIUS_CIRCLE, fg, fg);
        (void)l;
        lv_obj_t *r = make_card(box, AV(s, 54), AV(s, 24), AV(s, 28),
                                AV(s, 28), LV_RADIUS_CIRCLE, fg, fg);
        (void)r;
        lv_obj_t *wedge = make_card(box, AV(s, 32), AV(s, 34), AV(s, 36),
                                    AV(s, 36), 6, fg, fg);
        // 旋转以对象中心为轴,方块对角线朝下形成心形尖角
        lv_obj_set_style_transform_angle(wedge, 450, 0);
        break;
    }
    default: { // 月亮:暗圆 + 底色咬合出月牙
        uint32_t moon = 0x243450;
        lv_obj_t *base = make_card(box, AV(s, 20), AV(s, 22), AV(s, 56),
                                   AV(s, 56), LV_RADIUS_CIRCLE, moon, moon);
        (void)base;
        lv_obj_t *bite = make_card(box, AV(s, 40), AV(s, 12), AV(s, 56),
                                   AV(s, 56), LV_RADIUS_CIRCLE,
                                   AVATAR_BGS[5], AVATAR_BGS[5]);
        (void)bite;
        break;
    }
    }
}

static lv_obj_t *make_avatar(lv_obj_t *parent, int x, int y, int size,
                             int index) {
    if (index < 0 || index >= CARD_AVATAR_COUNT) index = 0;
    lv_obj_t *box = make_card(parent, x, y, size, size, LV_RADIUS_CIRCLE,
                              AVATAR_BGS[index], AVATAR_BGS[index]);
    draw_avatar_motif(box, index, size);
    return box;
}

static void save_avatar_to_nvs(void) {
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "avatar", (uint8_t)s_card.avatar) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}

// ---------------------------------------------------------------------------
// 收款码:qrdata 分区 mmap -> LVGL 图像描述符(零堆占用)
// 分区布局:8 字节头 "QR01"+宽高(小端),随后 120x120 RGB565 数据。
// ---------------------------------------------------------------------------
#define QR_HEADER_SIZE 8

static bool load_qr_mapped(void) {
    s_card.qr_mapped_ok = false;
    s_card.qr_mapped = NULL;
    esp_partition_iterator_t it = esp_partition_find(
        ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "qrdata");
    const esp_partition_t *part = it ? esp_partition_get(it) : NULL;
    esp_partition_iterator_release(it);
    if (!part) return false;

    uint8_t header[QR_HEADER_SIZE];
    if (esp_partition_read(part, 0, header, sizeof(header)) != ESP_OK) {
        return false;
    }
    if (memcmp(header, "QR01", 4) != 0) return false; // 分区无数据
    uint16_t w = (uint16_t)(header[4] | (header[5] << 8));
    uint16_t hh = (uint16_t)(header[6] | (header[7] << 8));
    if (w != QR_WIDTH || hh != QR_HEIGHT) return false;

    if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA,
                           &s_card.qr_mapped, &s_card.qr_map) != ESP_OK) {
        return false;
    }
    memset(&s_card.qr_dsc, 0, sizeof(s_card.qr_dsc));
    s_card.qr_dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    s_card.qr_dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    s_card.qr_dsc.header.w = QR_WIDTH;
    s_card.qr_dsc.header.h = QR_HEIGHT;
    s_card.qr_dsc.header.stride = QR_WIDTH * 2;
    s_card.qr_dsc.data = (const uint8_t *)s_card.qr_mapped + QR_HEADER_SIZE;
    s_card.qr_dsc.data_size = QR_BLOB_SIZE;
    s_card.qr_mapped_ok = true;
    return true;
}

static void unload_qr_mapped(void) {
    if (s_card.qr_mapped_ok) {
        esp_partition_munmap(s_card.qr_map);
        s_card.qr_mapped_ok = false;
    }
    s_card.qr_mapped = NULL;
}

// ---------------------------------------------------------------------------
// 公共 UI 构件
// ---------------------------------------------------------------------------
static lv_obj_t *make_label(lv_obj_t *parent, const char *text,
                            const lv_font_t *font, uint32_t color) {
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
    lv_label_set_text(l, text);
    return l;
}

static lv_obj_t *make_card(lv_obj_t *parent, int x, int y, int w, int h,
                           int radius, uint32_t bg, uint32_t border) {
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_remove_style_all(c);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_set_style_radius(c, radius, 0);
    lv_obj_set_style_bg_color(c, lv_color_hex(bg), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(border), 0);
    lv_obj_set_style_border_width(c, border == bg ? 0 : 1, 0);
    return c;
}

// 电量条:符号 + 百分比,右上角(ai-guide 默认规范)。读失败优雅降级为 "--%"。
static void build_battery_row(lv_obj_t *parent) {
    s_card.battery_icon = make_label(parent, LV_SYMBOL_BATTERY_FULL,
                                     &lv_font_montserrat_20, C_TEXT);
    lv_obj_align(s_card.battery_icon, LV_ALIGN_TOP_RIGHT, -64, 12);
    s_card.battery_text = make_label(parent, "--%", &app_font_16, C_TEXT);
    lv_obj_align(s_card.battery_text, LV_ALIGN_TOP_RIGHT, -16, 16);
}

static void refresh_battery(void) {
    if (!s_card.battery_text) return;
    int soc = bsp_battery_soc();
    if (soc < 0) {
        lv_label_set_text(s_card.battery_text, "--%");
        lv_obj_set_style_text_color(s_card.battery_text, lv_color_hex(C_TEXT_DIM), 0);
        lv_obj_add_flag(s_card.battery_icon, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_label_set_text_fmt(s_card.battery_text, "%d%%", soc);
    lv_obj_remove_flag(s_card.battery_icon, LV_OBJ_FLAG_HIDDEN);
    // 低电量红色提示;其余保持主文本色
    lv_obj_set_style_text_color(s_card.battery_text,
                                soc < 20 ? lv_color_hex(C_DANGER) : lv_color_hex(C_TEXT), 0);
    const char *sym = LV_SYMBOL_BATTERY_EMPTY;
    if (soc >= 80)      sym = LV_SYMBOL_BATTERY_FULL;
    else if (soc >= 60) sym = LV_SYMBOL_BATTERY_3;
    else if (soc >= 40) sym = LV_SYMBOL_BATTERY_2;
    else if (soc >= 20) sym = LV_SYMBOL_BATTERY_1;
    lv_label_set_text(s_card.battery_icon, sym);
    lv_obj_set_style_text_color(s_card.battery_icon,
                                soc < 20 ? lv_color_hex(C_DANGER) : lv_color_hex(C_TEXT), 0);
}

static void refresh_home_clock(void) {
    int64_t epoch = 0;
    card_clock_now(esp_timer_get_time(), &epoch);
    // 未校准的时钟(早于 CARD_TIME_MIN_VALID_EPOCH,如重启后无快照)
    // 显示占位,不把运行时长等垃圾值当成时刻展示。
    if (epoch < CARD_TIME_MIN_VALID_EPOCH) {
        if (s_card.time_label) lv_label_set_text(s_card.time_label, "--:--");
        if (s_card.date_label) {
            lv_label_set_text(s_card.date_label, "等待联网校时");
        }
        return;
    }
    // SNTP 返回 UTC,界面按北京时间 UTC+8 显示。
    int64_t local_epoch = epoch + 8 * 3600;
    card_date_t date;
    card_date_from_epoch(local_epoch, &date);
    char buf[40];
    if (s_card.time_label) {
        card_time_format(&date, buf, sizeof(buf));
        lv_label_set_text(s_card.time_label, buf);
    }
    if (s_card.date_label) {
        card_date_format(&date, buf, sizeof(buf));
        lv_label_set_text(s_card.date_label, buf);
    }
}

static void refresh_wifi_icon(void) {
    if (!s_card.wifi_icon) return;
    bool online = card_net_wifi_connected();
    lv_obj_set_style_text_color(s_card.wifi_icon,
                                online ? lv_color_hex(C_OK) : lv_color_hex(C_TEXT_DIM), 0);
}

// 1s 周期:时钟 + 电量 + 联网状态(运行于 LVGL 任务,已持锁)。
// 时钟只在主页刷新,其它页面不显示墙钟。
static void refresh_wifi_page(void); // 前置声明:tick 与页面构建共用
static void show_page(card_page_t page); // 前置声明:tick 脏标记刷新用
static void tick_cb(lv_timer_t *t) {
    (void)t;
    // 网页保存个人信息(httpd 线程只置脏标记):此处重载 NVS 文案并刷新。
    if (s_card.profile_dirty) {
        s_card.profile_dirty = false;
        load_texts_from_nvs();
        if (s_card.page == PAGE_HOME) {
            show_page(PAGE_HOME); // 重建主页:新昵称/留言/头像
        } else if (s_card.page == PAGE_PROFILE) {
            if (s_card.name_label) lv_label_set_text(s_card.name_label, s_card.name);
            if (s_card.msg_label) lv_label_set_text(s_card.msg_label, s_card.msg);
        }
    }
    if (s_card.page == PAGE_HOME) {
        refresh_home_clock();
        refresh_wifi_icon();
    } else if (s_card.page == PAGE_WIFI) {
        refresh_wifi_page(); // 热点状态/设备数实时刷新
    }
    refresh_battery();
}

// ---------------------------------------------------------------------------
// 主页
// ---------------------------------------------------------------------------
static void set_action_focus(int index) {
    s_card.focus = index;
    for (int i = 0; i < 2; i++) {
        bool sel = (i == index);
        lv_obj_t *btn = s_card.focus_btn[i];
        lv_obj_set_style_bg_color(btn, lv_color_hex(sel ? C_SURFACE_HI : C_SURFACE), 0);
        lv_obj_set_style_border_color(btn,
            lv_color_hex(sel ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(btn, sel ? 2 : 1, 0);
        // 选中态文本提亮为强调色,未选中用次级色:焦点一眼可辨
        lv_obj_t *label = lv_obj_get_child(btn, lv_obj_get_child_cnt(btn) - 1);
        lv_obj_set_style_text_color(label,
            lv_color_hex(sel ? C_ACCENT : C_TEXT_DIM), 0);
        lv_obj_t *icon = lv_obj_get_child(btn, 0);
        lv_obj_set_style_text_color(icon,
            lv_color_hex(sel ? C_ACCENT : C_TEXT_DIM), 0);
    }
}

static void build_home(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    // 状态栏:时间(24px) + 日期(16px) + 电量(右上) + 联网状态
    s_card.time_label = make_label(s_card.scr, "00:00", &app_font_24, C_TEXT);
    lv_obj_set_pos(s_card.time_label, 16, 8);
    s_card.date_label = make_label(s_card.scr, "", &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(s_card.date_label, 16, 40);
    s_card.wifi_icon = make_label(s_card.scr, LV_SYMBOL_WIFI,
                                  &lv_font_montserrat_20, C_TEXT_DIM);
    lv_obj_align(s_card.wifi_icon, LV_ALIGN_TOP_RIGHT, -110, 14);
    build_battery_row(s_card.scr);

    // 名片卡:头像圆环 + 姓名 + 状态行 + 留言
    lv_obj_t *card = make_card(s_card.scr, 12, 70, 216, 138, 16, C_SURFACE, C_BORDER);

    // 头像:NVS 预设序号,几何自绘(6 款可切换,见个人设置页)
    make_avatar(card, 16, 24, 64, s_card.avatar);

    // 昵称 24px;限宽截尾(DOT),避免长昵称覆盖状态行
    lv_obj_t *name = make_label(card, s_card.name, &app_font_24, C_TEXT);
    lv_obj_set_pos(name, 92, 12);
    lv_obj_set_width(name, 116);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    s_card.name_label = name;

    lv_obj_t *dot = make_card(card, 92, 52, 10, 10, LV_RADIUS_CIRCLE,
                              C_OK, C_OK);
    (void)dot;
    lv_obj_t *status = make_label(card, s_card.status, &app_font_16, C_OK);
    lv_obj_set_pos(status, 108, 46);

    lv_obj_t *msg = make_label(card, s_card.msg, &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(msg, 92, 76);
    lv_obj_set_width(msg, 116);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    s_card.msg_label = msg;

    // 未配网提示:没有存储凭据时,主页提示改指路"其它-连接WiFi"。
    bool unprovisioned = !card_net_has_credentials() && !card_net_wifi_connected();
    lv_obj_t *hint = make_label(s_card.scr,
                                unprovisioned ? HINT_UNPROV : HINT_HOME,
                                &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    // 底部动作区:相册 / 其它(UP/DOWN 切焦点,OK 进入)
    static const char *const action_icons[2] = {
        LV_SYMBOL_IMAGE, LV_SYMBOL_BARS,
    };
    static const char *const action_labels[2] = { LABEL_ALBUM, LABEL_MORE };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = make_card(s_card.scr, 12 + i * 112, 222, 104, 62, 12,
                                  C_SURFACE, C_BORDER);
        lv_obj_t *icon = make_label(btn, action_icons[i],
                                    &lv_font_montserrat_20, C_TEXT_DIM);
        lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, 8);
        lv_obj_t *label = make_label(btn, action_labels[i], &app_font_16, C_TEXT_DIM);
        lv_obj_align(label, LV_ALIGN_BOTTOM_MID, 0, -8);
        s_card.focus_btn[i] = btn;
    }

    set_action_focus(s_card.focus);
    refresh_home_clock();
    refresh_wifi_icon();
    refresh_battery();
}

// ---------------------------------------------------------------------------
// 相册页:三幅自绘小图( 日出 / 月夜 / 心跳 )
// ---------------------------------------------------------------------------
static void build_album_art(lv_obj_t *panel, int index) {
    // 清掉上一幅的内容(保留面板本身)
    while (lv_obj_get_child_cnt(panel) > 0) {
        lv_obj_delete(lv_obj_get_child(panel, 0));
    }
    switch (index) {
    case 0: { // 日出:半升的太阳
        lv_obj_t *sun = make_card(panel, 48, 72, 64, 64, LV_RADIUS_CIRCLE,
                                  0xFFD928, 0xFFD928);
        (void)sun;
        lv_obj_t *ground = make_card(panel, 0, 112, 160, 48, 0,
                                     0x14532D, 0x14532D);
        (void)ground;
        break;
    }
    case 1: { // 月夜:新月 + 星点
        lv_obj_t *moon = make_card(panel, 56, 48, 48, 48, LV_RADIUS_CIRCLE,
                                   C_TEXT, C_TEXT);
        lv_obj_t *bite = make_card(panel, 72, 40, 48, 48, LV_RADIUS_CIRCLE,
                                   C_SURFACE, C_SURFACE);
        (void)bite; (void)moon;
        static const int stars[3][2] = { { 28, 40 }, { 120, 36 }, { 40, 116 } };
        for (int i = 0; i < 3; i++) {
            lv_obj_t *star = make_card(panel, stars[i][0], stars[i][1], 4, 4,
                                       LV_RADIUS_CIRCLE, C_TEXT, C_TEXT);
            (void)star;
        }
        break;
    }
    default: { // 心跳:折线心电
        static const lv_point_precise_t ecg[] = {
            { 0, 80 }, { 36, 80 }, { 48, 44 }, { 60, 108 }, { 72, 80 },
            { 104, 80 }, { 116, 56 }, { 128, 96 }, { 140, 80 }, { 160, 80 },
        };
        // 注意:不修改面板样式(其他画作还要复用它的底色/圆角),只加子对象。
        lv_obj_t *line = lv_line_create(panel);
        lv_line_set_points(line, ecg, 10);
        lv_obj_set_style_line_color(line, lv_color_hex(C_DANGER), 0);
        lv_obj_set_style_line_width(line, 3, 0);
        lv_obj_center(line);
        break;
    }
    }
}

static void build_album(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    lv_obj_t *title = make_label(s_card.scr, LABEL_ALBUM, &app_font_24, C_TEXT);
    lv_obj_set_pos(title, 16, 10);
    build_battery_row(s_card.scr);

    s_card.album_index_label = make_label(s_card.scr, "1/3", &app_font_16, C_TEXT_DIM);
    lv_obj_align(s_card.album_index_label, LV_ALIGN_TOP_RIGHT, -16, 44);

    s_card.album_art = make_card(s_card.scr, 40, 76, 160, 160, 16,
                                 C_SURFACE, C_BORDER);

    s_card.album_caption = make_label(s_card.scr, "", &app_font_16, C_TEXT);
    lv_obj_align(s_card.album_caption, LV_ALIGN_BOTTOM_MID, 0, -40);

    lv_obj_t *hint = make_label(s_card.scr, HINT_ALBUM, &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    s_card.album_index = 0;
    build_album_art(s_card.album_art, s_card.album_index);

    char idx[16];
    snprintf(idx, sizeof(idx), "%d/%d", s_card.album_index + 1, ALBUM_COUNT);
    lv_label_set_text(s_card.album_index_label, idx);
    lv_label_set_text(s_card.album_caption, ALBUM_TITLES[s_card.album_index]);
}

static void album_show(int index) {
    s_card.album_index = (index + ALBUM_COUNT) % ALBUM_COUNT;
    build_album_art(s_card.album_art, s_card.album_index);
    char idx[16];
    snprintf(idx, sizeof(idx), "%d/%d", s_card.album_index + 1, ALBUM_COUNT);
    lv_label_set_text(s_card.album_index_label, idx);
    lv_label_set_text(s_card.album_caption, ALBUM_TITLES[s_card.album_index]);
}

// ---------------------------------------------------------------------------
// 其它页:三行列表(收款码 / 个人设置 / 连接WiFi)
// ---------------------------------------------------------------------------
static void refresh_list_focus(void) {
    for (int i = 0; i < 3; i++) {
        bool sel = (i == s_card.list_focus);
        lv_obj_t *row = s_card.list_rows[i];
        lv_obj_set_style_bg_color(row, lv_color_hex(sel ? C_SURFACE_HI : C_SURFACE), 0);
        lv_obj_set_style_border_color(row,
            lv_color_hex(sel ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(row, sel ? 2 : 1, 0);
        // 文本是行内唯一子对象
        lv_obj_t *label = lv_obj_get_child(row, 0);
        lv_obj_set_style_text_color(label,
            lv_color_hex(sel ? C_ACCENT : C_TEXT_DIM), 0);
    }
}

static void build_list(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    lv_obj_t *title = make_label(s_card.scr, LABEL_MORE, &app_font_24, C_TEXT);
    lv_obj_set_pos(title, 16, 10);
    build_battery_row(s_card.scr);

    static const char *const items[3] = { LABEL_QR, LABEL_PROFILE, LABEL_WIFI };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *row = make_card(s_card.scr, 16, 76 + i * 74, 208, 62, 12,
                                  C_SURFACE, C_BORDER);
        lv_obj_t *label = make_label(row, items[i], &app_font_16, C_TEXT_DIM);
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 12, 0);
        s_card.list_rows[i] = row;
    }

    lv_obj_t *hint = make_label(s_card.scr, HINT_BACK, &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);

    s_card.list_focus = 0;
    refresh_list_focus();
}

// ---------------------------------------------------------------------------
// 收款码页:显示上传的微信收款码(120x120 RGB565)
// ---------------------------------------------------------------------------
static void build_qr(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    // 标题行压到 28px 高,把纵向空间让给二维码
    lv_obj_t *title = make_label(s_card.scr, LABEL_QR, &app_font_24, C_TEXT);
    lv_obj_set_pos(title, 12, 5);
    build_battery_row(s_card.scr);

    // 白底承托区近满幅(224x224,四周仅 8px),源图 120x120 经 1.87x 缩放
    // 铺满白区;最近邻缩放保证码点边缘清晰可扫
    lv_obj_t *panel = make_card(s_card.scr, 8, 32, 224, 224, 12,
                                0xFFFFFF, 0xFFFFFF);

    if (load_qr_mapped()) {
        s_card.qr_image = lv_image_create(panel);
        lv_image_set_src(s_card.qr_image, &s_card.qr_dsc);
        // 120 -> 224:缩放比 224*256/120 ≈ 478(1.87x)
        lv_image_set_scale(s_card.qr_image, 478);
        lv_image_set_antialias(s_card.qr_image, false);
        lv_obj_center(s_card.qr_image);
    } else {
        s_card.qr_image = NULL;
        lv_obj_t *empty = make_label(panel, LABEL_QR_EMPTY,
                                     &app_font_16, 0x17202A);
        lv_obj_set_width(empty, 140);
        lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
        lv_obj_center(empty);
    }

    lv_obj_t *hint = make_label(s_card.scr, HINT_BACK, &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -8);
}

// ---------------------------------------------------------------------------
// 个人设置页:头像预览 + 昵称/说明展示 + 换头像(循环切换,即时存 NVS)。
// 文字编辑在手机配置页(POST /profile 写 NVS,脏标记经 tick 回填本页)。
// ---------------------------------------------------------------------------
static void refresh_profile_caption(void) {
    if (!s_card.profile_av_caption) return;
    char line[40];
    snprintf(line, sizeof(line), "%s%s", LABEL_PROFILE_CUR,
             AVATAR_NAMES[s_card.avatar % CARD_AVATAR_COUNT]);
    lv_label_set_text(s_card.profile_av_caption, line);
}

static void build_profile(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    lv_obj_t *title = make_label(s_card.scr, LABEL_PROFILE, &app_font_24, C_TEXT);
    lv_obj_set_pos(title, 16, 10);
    build_battery_row(s_card.scr);

    // 左侧:头像预览(96px) + 头像名称
    s_card.profile_avatar = make_avatar(s_card.scr, 16, 62, 96, s_card.avatar);
    s_card.profile_av_caption = make_label(s_card.scr, "", &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(s_card.profile_av_caption, 22, 168);
    refresh_profile_caption();

    // 右侧:昵称(24px,限宽截尾) + 个性化说明(16px,换行)
    lv_obj_t *name = make_label(s_card.scr, s_card.name, &app_font_24, C_TEXT);
    lv_obj_set_pos(name, 124, 66);
    lv_obj_set_width(name, 104);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    s_card.name_label = name;

    lv_obj_t *msg = make_label(s_card.scr, s_card.msg, &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(msg, 124, 106);
    lv_obj_set_width(msg, 104);
    lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
    s_card.msg_label = msg;

    // 换头像按钮:OK 单击循环切换,即时保存(纯 NVS 写,无阻塞调用)
    lv_obj_t *btn = make_card(s_card.scr, 16, 202, 208, 52, 12,
                              C_SURFACE, C_BORDER);
    lv_obj_t *label = make_label(btn, LABEL_PROFILE_AVATAR, &app_font_16, C_TEXT);
    lv_obj_center(label);
    (void)btn;

    // 提示行:文字编辑入口在手机配置页
    lv_obj_t *edit_hint = make_label(s_card.scr, LABEL_PROFILE_HINT,
                                     &app_font_16, C_TEXT_DIM);
    lv_obj_align(edit_hint, LV_ALIGN_BOTTOM_MID, 0, -34);

    lv_obj_t *hint = make_label(s_card.scr, HINT_BACK, &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -10);
}

// ---------------------------------------------------------------------------
// 连接WiFi页:SoftAP 配网状态(热点 FoloToy-xxxx,页面 192.168.4.1)
// ---------------------------------------------------------------------------
static void refresh_wifi_page(void) {
    if (!s_card.wifi_lines[0]) return;
    // 热点状态 + 名称
    bool ap_on = card_prov_ap_running();
    lv_label_set_text(s_card.wifi_lines[0],
                      ap_on ? WIFI_STATE_ON : WIFI_STATE_OFF);
    lv_obj_set_style_text_color(s_card.wifi_lines[0],
        lv_color_hex(ap_on ? C_OK : C_TEXT_DIM), 0);
    char ssid[20];
    card_prov_ap_ssid(ssid, sizeof(ssid));
    static char apname_line[36];
    snprintf(apname_line, sizeof(apname_line), "%s%.16s", WIFI_LINE_APNAME, ssid);
    lv_label_set_text(s_card.wifi_lines[1], apname_line);
    // 已连设备数(热点关闭时显示 -)
    int n = card_prov_sta_count();
    static char sta_line[40];
    if (n < 0) {
        snprintf(sta_line, sizeof(sta_line), "%s%s",
                 WIFI_LINE_STACNT, "-");
    } else if (n == 0) {
        snprintf(sta_line, sizeof(sta_line), "%s%s",
                 WIFI_LINE_STACNT, WIFI_LINE_STA0);
    } else {
        snprintf(sta_line, sizeof(sta_line), "%s%d", WIFI_LINE_STACNT, n);
    }
    lv_label_set_text(s_card.wifi_lines[2], sta_line);
    // 当前 STA 连接状态与所连 Wi-Fi 名称
    bool online = card_net_wifi_connected();
    char cur[33];
    card_net_current_ssid(cur, sizeof(cur));
    static char cur_line[64];
    snprintf(cur_line, sizeof(cur_line), "当前 Wi-Fi: %s%s",
             online ? cur : "未连接", online ? " (已连)" : "");
    lv_label_set_text(s_card.wifi_lines[4], cur_line);
    lv_obj_set_style_text_color(s_card.wifi_lines[4],
        lv_color_hex(online ? C_OK : C_TEXT_DIM), 0);
}

// 配网页按钮焦点(打开/关闭热点),UP/DOWN 高频切换,即时刷新
static void refresh_ap_focus(void) {
    for (int i = 0; i < 2; i++) {
        bool sel = (i == s_card.ap_focus);
        lv_obj_t *btn = s_card.ap_btn[i];
        lv_obj_set_style_bg_color(btn, lv_color_hex(sel ? C_SURFACE_HI : C_SURFACE), 0);
        lv_obj_set_style_border_color(btn,
            lv_color_hex(sel ? C_ACCENT : C_BORDER), 0);
        lv_obj_set_style_border_width(btn, sel ? 2 : 1, 0);
        lv_obj_t *label = lv_obj_get_child(btn, 0);
        lv_obj_set_style_text_color(label,
            lv_color_hex(sel ? C_ACCENT : C_TEXT_DIM), 0);
    }
}

static void build_wifi_page(void) {
    s_card.scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_card.scr, lv_color_hex(C_BG), 0);
    lv_obj_set_style_pad_all(s_card.scr, 0, 0);

    lv_obj_t *title = make_label(s_card.scr, LABEL_WIFI, &app_font_24, C_TEXT);
    lv_obj_set_pos(title, 16, 10);
    build_battery_row(s_card.scr);

    // 状态面板:热点状态/名称/已连设备/当前 Wi-Fi(地址固定,免占一行)
    lv_obj_t *panel = make_card(s_card.scr, 16, 66, 208, 148, 16, C_SURFACE, C_BORDER);
    s_card.wifi_lines[0] = make_label(panel, WIFI_STATE_OFF, &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(s_card.wifi_lines[0], 14, 12);
    s_card.wifi_lines[1] = make_label(panel, "", &app_font_16, C_TEXT);
    lv_obj_set_pos(s_card.wifi_lines[1], 14, 38);
    s_card.wifi_lines[2] = make_label(panel, WIFI_LINE_ADDR, &app_font_16, C_TEXT);
    lv_obj_set_pos(s_card.wifi_lines[2], 14, 62);
    s_card.wifi_lines[3] = make_label(panel, "-", &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(s_card.wifi_lines[3], 14, 86);
    s_card.wifi_lines[4] = make_label(panel, "", &app_font_16, C_TEXT_DIM);
    lv_obj_set_pos(s_card.wifi_lines[4], 14, 112);

    // 打开/关闭热点按钮(UP/DOWN 选择,OK 执行)
    static const char *const ap_labels[2] = { LABEL_AP_OPEN, LABEL_AP_CLOSE };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *btn = make_card(s_card.scr, 12 + i * 112, 228, 104, 52, 12,
                                  C_SURFACE, C_BORDER);
        lv_obj_t *label = make_label(btn, ap_labels[i], &app_font_16, C_TEXT_DIM);
        lv_obj_center(label);
        s_card.ap_btn[i] = btn;
    }

    lv_obj_t *hint = make_label(s_card.scr, WIFI_HINT, &app_font_16, C_TEXT_DIM);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -8);

    s_card.ap_focus = 0;
    refresh_ap_focus();
    refresh_wifi_page();
}

// ---------------------------------------------------------------------------
// 页面切换与按键
// ---------------------------------------------------------------------------
static void show_page(card_page_t page) {
    // 先构建新屏,加载完成后再删除旧屏(删除当前显示中的屏是不安全的)。
    lv_obj_t *prev = s_card.scr;
    s_card.page = page;
    s_card.time_label = NULL;
    s_card.date_label = NULL;
    s_card.wifi_icon = NULL;
    s_card.name_label = NULL;
    s_card.msg_label = NULL;
    s_card.album_art = NULL;
    s_card.album_caption = NULL;
    s_card.album_index_label = NULL;
    s_card.profile_avatar = NULL;
    s_card.profile_av_caption = NULL;
    for (int i = 0; i < 5; i++) s_card.wifi_lines[i] = NULL;
    s_card.ap_btn[0] = NULL;
    s_card.ap_btn[1] = NULL;
    switch (page) {
    case PAGE_HOME:    build_home();    break;
    case PAGE_ALBUM:   build_album();   break;
    case PAGE_LIST:    build_list();    break;
    case PAGE_QR:      build_qr();      break;
    case PAGE_PROFILE: build_profile(); break;
    case PAGE_WIFI:    build_wifi_page(); break;
    }
    lv_screen_load(s_card.scr);
    lv_obj_fade_in(s_card.scr, 200, 0); // 页面进入:200ms 淡入
    if (prev) lv_obj_delete(prev);
}

void card_app_mark_profile_dirty(void) {
    s_card.profile_dirty = true; // 单字布尔写,任意线程安全;tick 内消费
}

void card_app_enter(void) {
    // NVS:存放文案/时间快照/收款码。失败时应用仍可用(默认文案/未校时)。
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES ||
        nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    } else if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "NVS 初始化失败(0x%x),使用默认文案与时钟", (int)nvs_err);
    }
    load_texts_from_nvs();
    card_net_load_clock_snapshot(); // 先恢复时间快照,首屏即显示有效时刻
    card_fonts_selfcheck();

    s_card.focus = 0;
    s_card.list_focus = 0;
    s_card.profile_dirty = false;
    s_card.name_label = NULL;
    s_card.msg_label = NULL;
    s_card.profile_avatar = NULL;
    s_card.profile_av_caption = NULL;
    s_card.qr_mapped = NULL;
    s_card.qr_mapped_ok = false;
    s_card.saved_timer = NULL;
    s_card.tick_timer = NULL;
    show_page(PAGE_HOME);

    s_card.tick_timer = lv_timer_create(tick_cb, 1000, NULL);
}

void card_app_exit(void) {
    if (s_card.saved_timer) { lv_timer_delete(s_card.saved_timer); s_card.saved_timer = NULL; }
    if (s_card.tick_timer) { lv_timer_delete(s_card.tick_timer); s_card.tick_timer = NULL; }
    if (s_card.scr) { lv_obj_delete(s_card.scr); s_card.scr = NULL; }
    unload_qr_mapped();
}

void card_app_key(bsp_btn_t btn, bsp_btn_ev_t ev) {
    if (ev == BSP_BTN_RELEASE) return; // 抬起事件不参与交互
    if (s_menu_request) return;        // 已请求切换,吞掉后续按键

    switch (s_card.page) {
    case PAGE_HOME:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            if (btn == BSP_BTN_OK) s_menu_request = true; // 主页 OK 长按:维护菜单
            return;
        }
        if (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) {
            // 高频操作:即时切换焦点,无动画
            if (bsp_lvgl_lock(200)) {
                set_action_focus(s_card.focus ^ 1);
                bsp_lvgl_unlock();
            }
        } else if (btn == BSP_BTN_OK) {
            card_page_t target = s_card.focus == 0 ? PAGE_ALBUM : PAGE_LIST;
            if (bsp_lvgl_lock(200)) {
                show_page(target);
                bsp_lvgl_unlock();
            }
        }
        break;

    case PAGE_ALBUM:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            if (btn == BSP_BTN_OK && bsp_lvgl_lock(200)) {
                show_page(PAGE_HOME);
                bsp_lvgl_unlock();
            }
            return;
        }
        if (bsp_lvgl_lock(200)) {
            int delta = 0;
            if (btn == BSP_BTN_UP) delta = -1;
            else if (btn == BSP_BTN_DOWN || btn == BSP_BTN_OK) delta = 1;
            if (delta != 0) album_show(s_card.album_index + delta);
            bsp_lvgl_unlock();
        }
        break;

    case PAGE_LIST:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            if (btn == BSP_BTN_OK && bsp_lvgl_lock(200)) {
                show_page(PAGE_HOME);
                bsp_lvgl_unlock();
            }
            return;
        }
        if (bsp_lvgl_lock(200)) {
            if (btn == BSP_BTN_UP) {
                s_card.list_focus = (s_card.list_focus + 2) % 3; // 三项循环上移
            } else if (btn == BSP_BTN_DOWN) {
                s_card.list_focus = (s_card.list_focus + 1) % 3;
            } else if (btn == BSP_BTN_OK) {
                card_page_t target;
                if (s_card.list_focus == 0) target = PAGE_QR;
                else if (s_card.list_focus == 1) target = PAGE_PROFILE;
                else target = PAGE_WIFI;
                show_page(target);
                bsp_lvgl_unlock();
                return;
            }
            refresh_list_focus();
            bsp_lvgl_unlock();
        }
        break;

    case PAGE_PROFILE:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            if (btn == BSP_BTN_OK && bsp_lvgl_lock(200)) {
                show_page(PAGE_HOME);
                bsp_lvgl_unlock();
            }
            return;
        }
        // OK 单击:循环切换头像并即时保存(NVS 写为毫秒级,回调内可承受;
        // 不涉及 LVGL 之外的慢操作,符合按键回调非阻塞约定)
        if (btn == BSP_BTN_OK && bsp_lvgl_lock(200)) {
            s_card.avatar = (s_card.avatar + 1) % CARD_AVATAR_COUNT;
            save_avatar_to_nvs();
            // 重绘预览:先建新后删旧,避免过渡期无内容
            lv_obj_t *old = s_card.profile_avatar;
            s_card.profile_avatar =
                make_avatar(s_card.scr, 16, 62, 96, s_card.avatar);
            if (old) lv_obj_delete(old);
            refresh_profile_caption();
            bsp_lvgl_unlock();
        }
        break;

    case PAGE_QR:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            if (btn == BSP_BTN_OK && bsp_lvgl_lock(200)) {
                show_page(PAGE_HOME);
                bsp_lvgl_unlock();
            }
        }
        break;

    case PAGE_WIFI:
        if (ev != BSP_BTN_CLICK && ev != BSP_BTN_LONG) return;
        if (ev == BSP_BTN_LONG) {
            // 退出配网页:异步请求停止热点并恢复 STA(worker 执行);返回主页
            card_prov_request_stop_resume();
            if (bsp_lvgl_lock(200)) {
                show_page(PAGE_HOME);
                bsp_lvgl_unlock();
            }
            return;
        }
        if (bsp_lvgl_lock(200)) {
            if (btn == BSP_BTN_UP || btn == BSP_BTN_DOWN) {
                s_card.ap_focus ^= 1; // 两按钮:UP/DOWN 均切换焦点
                refresh_ap_focus();
            } else if (btn == BSP_BTN_OK) {
                // 异步请求:热点/BluFi 启停调用链深,由 worker 执行,
                // 这里只投递命令;页面状态由 1s tick 刷新。
                if (s_card.ap_focus == 0) card_prov_request_start();  // 打开热点
                else card_prov_request_stop_resume();
                refresh_wifi_page();
            }
            bsp_lvgl_unlock();
        }
        break;
    }
}
