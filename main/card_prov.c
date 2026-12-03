// main/card_prov.c —— SoftAP 网页配网实现(见 card_prov.h)。
//
// 网页交互协议:
//   GET  /        -> 内嵌中文配置页(HTML)
//   GET  /status  -> 连接状态/事件日志/已存凭据/当前个人信息(JSON,轮询)
//   GET  /scan    -> 扫描列表 JSON(防手输错误)
//   POST /save    -> "ssid=<url编码>&pwd=<url编码>";保存凭据后自动恢复 STA 连接
//   POST /profile -> "name=<url编码>&msg=<url编码>&avatar=<0..5>";
//                    保存个人信息(昵称/个性化说明/头像)到 NVS 并通知
//                    card_app 脏标记刷新(设备界面 1s 内自动更新)
//   POST /qr      -> 原始 RGB565 字节(120x120=28800 字节,浏览器端裁剪压缩)
//   POST /close   -> 网页请求关闭热点
// 并发说明:httpd 回调运行在 httpd 任务;只做有界操作,改状态/写 NVS,
// 不触碰 LVGL。保存 Wi-Fi 后延迟 1.5s 关闭配网(给响应留出发送时间)。
#include "card_prov.h"

#include "card_app.h"
#include "card_blufi.h"
#include "card_form.h"
#include "card_net.h"

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "card_prov";

#define QR_WIDTH 120
#define QR_HEIGHT 120
#define QR_BLOB_SIZE (QR_WIDTH * QR_HEIGHT * 2)
#define AP_SSID_PREFIX "FoloToy-"
// 保存后不再立刻关闭热点:配网页需要轮询进度。90 秒无操作自动退出。
#define PROV_SHUTDOWN_DELAY_US (90LL * 1000 * 1000)
// worker 任务栈:注意 ESP-IDF 的 xTaskCreate 栈深参数单位是"字节"。
// 栈从堆分配,配网期堆底线贴地(曾 2KB 导致 LVGL 分配失败冻结),栈尽量
// 收敛:worker 只做 AP/HTTP 生命周期(BT 栈已开机常驻),6KB 够用。
#define PROV_WORKER_STACK_SIZE 6144

typedef enum {
    PROV_STATE_RUNNING = 0,
    PROV_STATE_WIFI_SAVED,
    PROV_STATE_QR_SAVED,
    PROV_STATE_ERROR,
} prov_state_t;

typedef struct {
    bool active;
    bool close_requested; // 网页已点"关闭热点",期间不再刷新无操作期限
    bool ap_netif_ready;
    bool wifi_ap_started;
    esp_netif_t *ap_netif;
    httpd_handle_t server;
    char ap_ssid[20];
    esp_timer_handle_t shutdown_timer;
    volatile prov_state_t state;
} card_prov_t;

static card_prov_t s_prov;
static esp_event_handler_instance_t s_ap_sta_conn_h;
static esp_event_handler_instance_t s_ap_sta_disc_h;
static esp_event_handler_instance_t s_ap_start_h;
static esp_event_handler_instance_t s_ap_stop_h;

bool card_prov_active(void) { return s_prov.active; }
int card_prov_state(void) { return (int)s_prov.state; }

void card_prov_ap_ssid(char *buf, int size) {
    if (buf == NULL || size <= 0) return;
    strlcpy(buf, s_prov.ap_ssid, (size_t)size);
}

bool card_prov_ap_running(void) { return s_prov.wifi_ap_started; }

int card_prov_sta_count(void) {
    if (!s_prov.wifi_ap_started) return -1;
    wifi_sta_list_t sta = { 0 };
    if (esp_wifi_ap_get_sta_list(&sta) != ESP_OK) return -1;
    return (int)sta.num;
}

// ---------------------------------------------------------------------------
// 内嵌配置页(中文;收款码在浏览器端完成居中裁剪 + 缩放 + RGB565 压缩)
// ---------------------------------------------------------------------------
static const char PROV_PAGE[] =
"<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>FoloToy 设备配置</title>"
"<style>body{font-family:sans-serif;background:#0d1420;color:#f2f6fa;"
"max-width:420px;margin:0 auto;padding:16px}h2{font-size:18px}"
"input,select,button{width:100%;box-sizing:border-box;padding:10px;margin:6px 0;"
"border-radius:8px;border:1px solid #2a3a55;background:#1a2436;"
"color:#f2f6fa;font-size:16px}button{background:#2a5a8a;font-weight:bold}"
"label{font-size:14px;color:#8fa3bd}#msg{font-size:14px;color:#4ade80;"
"min-height:20px}.card{background:#1a2436;border-radius:12px;"
"padding:12px;margin:12px 0}p{font-size:13px;color:#8fa3bd}"
"#log{background:#0a0f1a;border:1px solid #2a3a55;border-radius:8px;"
"padding:8px;font-size:13px;color:#8fa3bd;min-height:80px;"
"max-height:180px;overflow-y:auto;line-height:1.5}</style></head>"
"<body><h2>FoloToy 设备配置</h2>"
"<div class=\"card\"><label>Wi-Fi 名称(仅支持 2.4G,可从扫描列表选择)</label>"
"<input id=\"ssid\" maxlength=\"32\" placeholder=\"请输入或从下方列表选择\">"
"<select id=\"ssidlist\" onchange=\"document.getElementById('ssid').value=this.value\">"
"<option value=\"\">-- 扫描到的 Wi-Fi --</option></select>"
"<button onclick=\"loadScan()\">重新扫描</button>"
"<label>Wi-Fi 密码</label>"
"<input id=\"pwd\" type=\"password\" maxlength=\"64\" placeholder=\"请输入密码\">"
"<button id=\"savebtn\" onclick=\"saveWifi()\">保存并连接</button></div>"
"<div class=\"card\"><label>微信收款码图片(自动裁剪压缩)</label>"
"<input type=\"file\" id=\"qrfile\" accept=\"image/*\">"
"<button onclick=\"uploadQr()\">上传收款码</button>"
"<p>图片将在手机端居中裁剪并压缩为 120×120 后上传。</p></div>"
"<div class=\"card\"><label>个人信息(证件卡展示)</label>"
"<label>昵称</label>"
"<input id=\"pname\" maxlength=\"8\" placeholder=\"最多 8 个字\">"
"<label>个性化说明</label>"
"<input id=\"pmsg\" maxlength=\"16\" placeholder=\"一句话介绍自己,最多 16 字\">"
"<label>头像</label>"
"<select id=\"pavatar\">"
"<option value=\"0\">人形(默认)</option>"
"<option value=\"1\">星形</option>"
"<option value=\"2\">太阳</option>"
"<option value=\"3\">叶芽</option>"
"<option value=\"4\">爱心</option>"
"<option value=\"5\">月亮</option>"
"</select>"
"<button onclick=\"saveProfile()\">保存个人信息</button>"
"<p>保存后设备界面将在 1 秒内自动刷新;头像也可在设备"
"「其它-个人设置」页用 OK 键直接切换。</p></div>"
"<div class=\"card\"><button onclick=\"closeAp()\">关闭热点(切回 Wi-Fi 联网)</button></div>"
"<div class=\"card\"><label>连接进度(实时日志)</label>"
"<div id=\"log\">等待设备事件...</div></div>"
"<div id=\"msg\"></div>"
"<p>保存后请保持本页面打开以观察进度;设备连上 Wi-Fi 后会自动校准时间。</p>"
"<script>"
"const msgEl=document.getElementById('msg');"
"const logEl=document.getElementById('log');"
"let shownLogs=0;let pollTimer=null;let done=false;let fails=0;"
"function msg(t){msgEl.textContent=t}"
"function addLog(t){const d=document.createElement('div');"
"d.textContent=t;logEl.appendChild(d);logEl.scrollTop=logEl.scrollHeight}"
"async function pollStatus(){"
"if(done)return;"
"try{"
"const r=await fetch('/status');"
"if(!r.ok)return;"
"fails=0;"
"const j=await r.json();"
"const sidEl=document.getElementById('ssid');"
"const pwdEl=document.getElementById('pwd');"
"if(j.ssid&&!sidEl.value)sidEl.value=j.ssid;" // 预填当前 Wi-Fi,方便换网时微调
"if(j.pwd&&!pwdEl.value)pwdEl.value=j.pwd;"  // 预填已存密码
"const pnEl=document.getElementById('pname');"
"const pmEl=document.getElementById('pmsg');"
"const paEl=document.getElementById('pavatar');"
"if(j.name&&!pnEl.value)pnEl.value=j.name;"          // 预填个人信息
"if(j.msg&&!pmEl.value)pmEl.value=j.msg;"
"if(j.avatar!==undefined&&!paEl.dataset.filled){"
"paEl.value=String(j.avatar);paEl.dataset.filled='1'}"
"if(j.logs&&j.logs.length>shownLogs){"
"for(let i=shownLogs;i<j.logs.length;i++)addLog(j.logs[i]);"
"shownLogs=j.logs.length}"
"}catch(e){"
"fails++;"
"if(fails>=3){"
"done=true;if(pollTimer)clearInterval(pollTimer);"
"msg('设备已退出配网模式。若已保存 Wi-Fi，配置完成，可关闭本页面。')}"
"}"
"}"
"pollTimer=setInterval(pollStatus,2000);pollStatus();"
"let scanList=[];"
"async function loadScan(){"
"try{const r=await fetch('/scan');if(!r.ok)return;"
"const j=await r.json();scanList=j;"
"const sel=document.getElementById('ssidlist');"
"sel.innerHTML='<option value=\"\">-- 扫描到的 Wi-Fi --</option>';"
"for(const ap of j){const o=document.createElement('option');"
"o.value=ap.ssid;o.textContent=ap.ssid+' ('+ap.rssi+'dBm'+(ap.auth===0?',免密':',需密码')+')';"
"sel.appendChild(o)}}catch(e){}}"
"loadScan();"
"async function saveWifi(){"
"const s=document.getElementById('ssid').value;"
"const p=document.getElementById('pwd').value;"
"if(!s){msg('请输入 Wi-Fi 名称');return}"
"const ap=scanList.find(a=>a.ssid===s);"
"if(ap&&ap.auth!==0&&!p){msg('该 Wi-Fi 需要密码，请填写后再保存');return}"
"const body=new URLSearchParams({ssid:s,pwd:p}).toString();"
"const r=await fetch('/save',{method:'POST',body:body});"
"msg(r.ok?'':'保存失败，请重试');"
"if(!r.ok)return;"
"const b=document.getElementById('savebtn');b.textContent='已保存,正在连接...';}"
"async function closeAp(){"
"await fetch('/close',{method:'POST'});"
"msg('热点关闭中,设备将直接通过 Wi-Fi 联网')}"
"async function uploadQr(){"
"const f=document.getElementById('qrfile').files[0];"
"if(!f){msg('请先选择图片');return}"
"const img=new Image();img.src=await new Promise(r=>{"
"const rd=new FileReader();rd.onload=()=>r(rd.result);rd.readAsDataURL(f)});"
"await new Promise(r=>{img.onload=r});"
"const side=Math.min(img.width,img.height);"
"const cv=document.createElement('canvas');cv.width=120;cv.height=120;"
"const ctx=cv.getContext('2d');"
"ctx.fillStyle='#ffffff';ctx.fillRect(0,0,120,120);"
"ctx.drawImage(img,(img.width-side)/2,(img.height-side)/2,side,side,0,0,120,120);"
"const d=ctx.getImageData(0,0,120,120).data;"
"const buf=new ArrayBuffer(28800);const dv=new DataView(buf);"
"let o=0;for(let i=0;i<d.length;i+=4){"
"const v=((d[i]>>3)<<11)|((d[i+1]>>2)<<5)|(d[i+2]>>3);"
"dv.setUint16(o,v,true);o+=2}"
"const r=await fetch('/qr',{method:'POST',body:buf,"
"headers:{'Content-Type':'application/octet-stream'}});"
"msg(r.ok?'收款码已保存':'上传失败，请重试')}"
"async function saveProfile(){"
"const n=document.getElementById('pname').value.trim();"
"const m=document.getElementById('pmsg').value.trim();"
"const a=document.getElementById('pavatar').value;"
"if(!n){msg('昵称不能为空');return}"
"const body=new URLSearchParams({name:n,msg:m,avatar:a}).toString();"
"const r=await fetch('/profile',{method:'POST',body:body});"
"msg(r.ok?'个人信息已保存,设备界面将自动刷新':'保存失败,请重试')}"
"</script></body></html>";

// ---------------------------------------------------------------------------
// HTTP 处理器
// ---------------------------------------------------------------------------
static void refresh_inactivity_exit(void); // 页面活动刷新无操作退出期限(定义在后)

static esp_err_t handler_index(httpd_req_t *req) {
    ESP_LOGI(TAG, "HTTP GET / (配置页请求到达)");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    // 禁止缓存:固件更新页面内容后,手机端强制拉取最新版
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    esp_err_t ret = httpd_resp_send(req, PROV_PAGE, HTTPD_RESP_USE_STRLEN);
    refresh_inactivity_exit();
    return ret;
}

// 最小 URL 解码与表单字段解析:见 card_form.h(纯逻辑,含宿主测试)。
// 历史教训:旧实现破坏性分词导致 pwd 永远解析为空,已移至 card_form。

// 保存完成后延迟关闭配网:给 HTTP 响应留出发送时间。
static void shutdown_cb(void *arg) {
    (void)arg;
    ESP_LOGW(TAG, "退出配网(%s)",
             s_prov.close_requested ? "网页关闭热点" : "90s 无操作到期");
    // 交给配网 worker:stop 含 BLE 挂起等生命周期操作,不在 esp_timer 任务里跑
    card_prov_request_stop_resume();
}

static void schedule_exit(int64_t delay_us) {
    if (s_prov.shutdown_timer) esp_timer_stop(s_prov.shutdown_timer);
    else {
        const esp_timer_create_args_t args = {
            .callback = shutdown_cb,
            .name = "prov_exit",
        };
        if (esp_timer_create(&args, &s_prov.shutdown_timer) != ESP_OK) return;
    }
    esp_timer_start_once(s_prov.shutdown_timer, delay_us);
}

// 无操作自动退出:页面轮询/保存/上传等任何活动都会重置 90s 期限。
// 页面关闭后轮询停止,90s 后自动退出配网并恢复 STA 联网。
static void refresh_inactivity_exit(void) {
    if (s_prov.close_requested) return;
    schedule_exit(PROV_SHUTDOWN_DELAY_US);
}

// SoftAP 与 BLE 二选一共存策略:手机接入热点期间暂停 BLE 广播与连接,
// 避免射频跳信道导致关联失败;最后一个设备离开后恢复广播。
static void ap_sta_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    (void)arg;
    (void)base;
    (void)data;
    if (!s_prov.active) return;
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        ESP_LOGI(TAG, "配网客户端接入热点");
        card_blufi_suspend();
        card_net_yield_to_ap(); // STA 让路:热点信道/占空比不被 STA 活动影响
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (card_prov_sta_count() <= 0) {
            ESP_LOGI(TAG, "配网客户端全部离开");
            // 热点在线期间 BLE 保持静默(共存冲突);此时可安全发起延后的
            // STA 连接(凭据已保存时),设备联网校时,热点不受影响
            card_net_try_deferred_connect();
        }
    } else if (id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "热点上线,BLE 静默(避免 DHCP/关联共存冲突)");
        card_blufi_suspend();
    } else if (id == WIFI_EVENT_AP_STOP) {
        // 配网退出时热点停止:恢复广播供小程序继续可用
        ESP_LOGI(TAG, "热点已停止(恢复 BLE 广播)");
        card_blufi_resume();
    }
}


// /status:连接状态 + 事件日志 + 已存凭据/个人信息(供页面预填),轮询展示进度。
static esp_err_t handler_status(httpd_req_t *req) {
    ESP_LOGD(TAG, "HTTP GET /status");
    char logs[1024];
    card_net_logs_json(logs, sizeof(logs));
    char ssid[33];
    card_net_current_ssid(ssid, sizeof(ssid));
    char ip[16];
    card_net_current_ip(ip, sizeof(ip));

    // 已存凭据与个人信息(本机局域网页面,供换网/编辑时预填)
    char pwd[65] = { 0 };
    char name[33] = { 0 };
    char msg[65] = { 0 };
    uint8_t avatar = 0;
    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(pwd);
        nvs_get_str(h, "wifi_pwd", pwd, &len);
        len = sizeof(name);
        nvs_get_str(h, "name", name, &len);
        len = sizeof(msg);
        nvs_get_str(h, "msg", msg, &len);
        nvs_get_u8(h, "avatar", &avatar);
        nvs_close(h);
    }
    // JSON 安全:替换引号与反斜杠
    for (char *p = pwd; *p; p++) {
        if (*p == '"' || *p == '\\') *p = '\'';
    }
    for (char *p = name; *p; p++) {
        if (*p == '"' || *p == '\\') *p = '\'';
    }
    for (char *p = msg; *p; p++) {
        if (*p == '"' || *p == '\\') *p = '\'';
    }

    static char body[2048];
    int n = snprintf(body, sizeof(body),
                     "{\"state\":%d,\"ssid\":\"%.32s\",\"pwd\":\"%.64s\","
                     "\"name\":\"%.32s\",\"msg\":\"%.64s\",\"avatar\":%u,"
                     "\"ip\":\"%.15s\",\"ap\":%d,\"sta\":%d,\"logs\":%s}",
                     card_net_state(), ssid, pwd, name, msg,
                     (unsigned)avatar, ip,
                     s_prov.wifi_ap_started ? 1 : 0,
                     card_prov_sta_count(), logs);
    if (n < 0 || n >= (int)sizeof(body)) n = sizeof(body) - 1;
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_send(req, body, n);
    refresh_inactivity_exit(); // 页面仍在轮询 = 配网会话保持活跃
    return ret;
}

// POST /profile:保存个人信息(昵称/个性化说明/头像)到 NVS,并通知
// card_app 在 LVGL 任务内刷新界面(httpd 线程只置脏标记,不碰 LVGL)。
static esp_err_t handler_profile(httpd_req_t *req) {
    ESP_LOGI(TAG, "HTTP POST /profile (个人信息提交到达)");
    char body[512];
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too long");
        return ESP_OK;
    }
    int got = 0;
    while (got < len) { // 分块接收,单次 recv 可能只收到部分
        int n = httpd_req_recv(req, body + got, len - got);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
            return ESP_OK;
        }
        got += n;
    }
    body[got] = '\0';

    char name[33] = { 0 }, msg[65] = { 0 }, av_str[8] = { 0 };
    card_form_field(body, "name", name, sizeof(name));
    card_form_field(body, "msg", msg, sizeof(msg));
    card_form_field(body, "avatar", av_str, sizeof(av_str));
    if (name[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "name required");
        return ESP_OK;
    }
    int av = atoi(av_str);
    if (av < 0 || av >= CARD_AVATAR_COUNT) av = 0;

    nvs_handle_t h;
    if (nvs_open("passport_card", NVS_READWRITE, &h) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "nvs open failed");
        return ESP_OK;
    }
    nvs_set_str(h, "name", name);
    nvs_set_str(h, "msg", msg);
    nvs_set_u8(h, "avatar", (uint8_t)av);
    nvs_commit(h);
    nvs_close(h);
    ESP_LOGI(TAG, "个人信息已保存: name=%.32s msg长度=%d avatar=%d",
             name, (int)strlen(msg), av);

    card_app_mark_profile_dirty(); // 设备界面 1s tick 内自动刷新
    httpd_resp_send(req, "OK", 2);
    refresh_inactivity_exit();
    return ESP_OK;
}

static esp_err_t handler_save(httpd_req_t *req) {
    ESP_LOGI(TAG, "HTTP POST /save (Wi-Fi 配置提交到达)");
    char body[512];
    int len = req->content_len;
    if (len <= 0 || len >= (int)sizeof(body)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "body too long");
        s_prov.state = PROV_STATE_ERROR;
        return ESP_OK;
    }
    int got = 0;
    while (got < len) { // 分块接收,单次 recv 可能只收到部分
        int n = httpd_req_recv(req, body + got, len - got);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
            s_prov.state = PROV_STATE_ERROR;
            return ESP_OK;
        }
        got += n;
    }
    body[got] = '\0';
    // 诊断(密码打码):确认浏览器实际发来的字段——定位"输入了密码但
    // 设备收到空密码"发生在手机侧还是解析侧
    ESP_LOGI(TAG, "/save 收到 body: len=%d, ssid字段=%s pwd字段=%s pwd值长度=%d",
             len, strstr(body, "ssid=") ? "有" : "无",
             strstr(body, "pwd=") ? "有" : "无",
             (int)strlen(strstr(body, "pwd=") ? strstr(body, "pwd=") + 4 : ""));

    char ssid[33] = { 0 }, pwd[65] = { 0 };
    card_form_field(body, "ssid", ssid, sizeof(ssid));
    card_form_field(body, "pwd", pwd, sizeof(pwd));
    if (ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ssid required");
        s_prov.state = PROV_STATE_ERROR;
        return ESP_OK;
    }

    // AP 模式下 esp_wifi_set_config(WIFI_IF_STA) 会报模式错误:
    // 先把凭据存入 NVS,立即以 APSTA 模式恢复联网(热点保持在线供页面
    // 轮询进度),90 秒后自动退出配网。
    card_net_save_credentials(ssid, pwd);
    s_prov.state = PROV_STATE_WIFI_SAVED;
    ESP_LOGI(TAG, "收到 Wi-Fi 配置, SSID=%.32s", ssid);
    httpd_resp_send(req, "OK", 2);
    card_net_resume_after_provisioning(); // 立即连接;热点开关由用户控制
    refresh_inactivity_exit(); // 90s 无操作后自动退出,页面活跃则续期
    return ESP_OK;
}

// /scan:配网启动时的扫描缓存,供页面点选 SSID(防手输错误)
static esp_err_t handler_scan(httpd_req_t *req) {
    static char body[2048];
    int n = card_net_scan_json(body, sizeof(body));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, body, n);
}

// POST /close:网页"关闭热点"按钮 -> 延迟退出配网并恢复 STA。
static esp_err_t handler_close(httpd_req_t *req) {
    ESP_LOGI(TAG, "HTTP POST /close (网页关闭热点)");
    s_prov.close_requested = true; // 之后不再刷新无操作期限
    httpd_resp_send(req, "OK", 2);
    schedule_exit(500LL * 1000); // 0.5 秒后关闭热点,给响应留出发送时间
    return ESP_OK;
}

static esp_err_t handler_qr(httpd_req_t *req) {
    ESP_LOGI(TAG, "HTTP POST /qr (收款码上传到达)");
    if (req->content_len != QR_BLOB_SIZE) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "expect 28800 bytes RGB565 120x120");
        s_prov.state = PROV_STATE_ERROR;
        return ESP_OK;
    }
    static uint8_t qr_buf[QR_BLOB_SIZE]; // httpd 任务栈有限,用静态缓冲
    int received = 0;
    while (received < QR_BLOB_SIZE) {
        int n = httpd_req_recv(req, (char *)qr_buf + received,
                               QR_BLOB_SIZE - received);
        if (n <= 0) {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv failed");
            s_prov.state = PROV_STATE_ERROR;
            return ESP_OK;
        }
        received += n;
    }

    // 写入收款码专用分区(qrdata,见 partitions.csv):8 字节头
    // "QR01"+宽高(小端)+RGB565 数据。显示侧 esp_partition_mmap 零堆读取。
    esp_partition_iterator_t it = esp_partition_find(
        ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "qrdata");
    const esp_partition_t *part = it ? esp_partition_get(it) : NULL;
    esp_partition_iterator_release(it);
    if (!part) {
        ESP_LOGE(TAG, "qrdata 分区不存在");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no qrdata partition");
        s_prov.state = PROV_STATE_ERROR;
        return ESP_OK;
    }
    uint8_t header[8] = { 'Q', 'R', '0', '1',
                          QR_WIDTH & 0xFF, (uint8_t)(QR_WIDTH >> 8),
                          QR_HEIGHT & 0xFF, (uint8_t)(QR_HEIGHT >> 8) };
    esp_err_t err = esp_partition_erase_range(part, 0, part->size);
    if (err == ESP_OK) {
        err = esp_partition_write(part, 0, header, sizeof(header));
    }
    if (err == ESP_OK) {
        err = esp_partition_write(part, sizeof(header), qr_buf, received);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "收款码写入分区失败: %s", esp_err_to_name(err));
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed");
        s_prov.state = PROV_STATE_ERROR;
        return ESP_OK;
    }
    s_prov.state = PROV_STATE_QR_SAVED;
    ESP_LOGI(TAG, "收款码已保存(%d 字节)", received);
    httpd_resp_send(req, "OK", 2);
    refresh_inactivity_exit();
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// SoftAP 生命周期
// ---------------------------------------------------------------------------
bool card_prov_start(void) {
    if (s_prov.active) return true;

    card_net_pause_for_provisioning();

    if (!s_prov.ap_netif) {
        s_prov.ap_netif = esp_netif_create_default_wifi_ap();
        if (!s_prov.ap_netif) {
            s_prov.state = PROV_STATE_ERROR;
            card_blufi_suspend();
            return false;
        }
        s_prov.ap_netif_ready = true;
    }

    // 热点名:FoloToy- + MAC 后 4 位十六进制
    uint8_t mac[6] = { 0 };
    esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_prov.ap_ssid, sizeof(s_prov.ap_ssid), AP_SSID_PREFIX "%02X%02X",
             mac[4], mac[5]);

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err == ESP_OK) {
        wifi_config_t ap_cfg = {
            .ap = {
                .ssid_len = 0,          // 0 = 按实际 ssid 长度
                .channel = 6,           // 2.4G 常用信道
                .max_connection = 4,
                .authmode = WIFI_AUTH_OPEN,
                .pmf_cfg = { .required = false },
            },
        };
        strlcpy((char *)ap_cfg.ap.ssid, s_prov.ap_ssid, sizeof(ap_cfg.ap.ssid));
        err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
    }
    if (err == ESP_OK) err = esp_wifi_start();
    if (err == ESP_OK) {
        s_prov.wifi_ap_started = true;
        card_net_mark_wifi_started(); // APSTA 射频已运行,延后连接依赖此标志
        // 热点上还没有设备,此刻扫描跳信道无危害:缓存 AP 列表供页面点选
        card_net_request_scan();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SoftAP 启动失败: %s", esp_err_to_name(err));
        s_prov.state = PROV_STATE_ERROR;
        card_blufi_suspend();
        card_net_resume_after_provisioning();
        return false;
    }

    httpd_config_t http_cfg = HTTPD_DEFAULT_CONFIG();
    http_cfg.recv_wait_timeout = 20; // 上传 28.8KB 需要更长的等待
    http_cfg.stack_size = 4096; // /status 大缓冲已改静态分配;配网期堆贴地,栈收敛
    http_cfg.lru_purge_enable = true;
    err = httpd_start(&s_prov.server, &http_cfg);
    if (err == ESP_OK) {
        httpd_uri_t uri_index = { .uri = "/", .method = HTTP_GET,
                                  .handler = handler_index };
        httpd_uri_t uri_status = { .uri = "/status", .method = HTTP_GET,
                                   .handler = handler_status };
        httpd_uri_t uri_save = { .uri = "/save", .method = HTTP_POST,
                                 .handler = handler_save };
        httpd_uri_t uri_close = { .uri = "/close", .method = HTTP_POST,
                                  .handler = handler_close };
        httpd_uri_t uri_qr = { .uri = "/qr", .method = HTTP_POST,
                               .handler = handler_qr };
        httpd_uri_t uri_scan = { .uri = "/scan", .method = HTTP_GET,
                                 .handler = handler_scan };
        httpd_uri_t uri_profile = { .uri = "/profile", .method = HTTP_POST,
                                    .handler = handler_profile };
        httpd_register_uri_handler(s_prov.server, &uri_index);
        httpd_register_uri_handler(s_prov.server, &uri_status);
        httpd_register_uri_handler(s_prov.server, &uri_save);
        httpd_register_uri_handler(s_prov.server, &uri_close);
        httpd_register_uri_handler(s_prov.server, &uri_qr);
        httpd_register_uri_handler(s_prov.server, &uri_scan);
        httpd_register_uri_handler(s_prov.server, &uri_profile);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务启动失败: %s", esp_err_to_name(err));
        esp_wifi_stop();
        s_prov.wifi_ap_started = false;
        s_prov.state = PROV_STATE_ERROR;
        card_blufi_suspend();
        card_net_resume_after_provisioning();
        return false;
    }

    s_prov.active = true;
    s_prov.state = PROV_STATE_RUNNING;
    s_prov.close_requested = false;
    card_net_log_clear(); // 页面日志只显示本次配网会话
    ESP_LOGI(TAG, "配网模式:热点 %s,配置页 http://192.168.4.1", s_prov.ap_ssid);
    ESP_LOGI(TAG, "配网就绪 heap 空闲=%lu 最大块=%lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));

    // 蓝牙:【实验 v21】BT 栈未常驻,此处不再尝试初始化(worker 栈不满足
    // NimBLE 初始化深度);suspend/resume 均为 no-op,热点独占射频。
    // 恢复 BT 常驻后此段恢复为 card_blufi_start()+resume。
    ESP_LOGI(TAG, "BluFi 不可用(实验版 BT 未初始化),网页配网独立运行");

    // 注册 AP 站点事件:驱动 BLE 挂起/恢复(二选一共存策略)
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED,
                                        ap_sta_event, NULL, &s_ap_sta_conn_h);
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED,
                                        ap_sta_event, NULL, &s_ap_sta_disc_h);
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_START,
                                        ap_sta_event, NULL, &s_ap_start_h);
    esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_AP_STOP,
                                        ap_sta_event, NULL, &s_ap_stop_h);

    // 热点一上线立即静默 BLE:AP_STACONNECTED 才挂起太晚——手机的 DHCP
    // 交互发生在关联完成后的瞬间,BLE 广播共存冲突会让 DHCP 失败(真机:
    // 手机关联 76s 却拿不到 IP/打不开配置页,v3 全禁 BLE 时一切正常)。
    // 热点停止(WIFI_EVENT_AP_STOP,配网退出)时由 ap_sta_event 恢复广播。
    card_blufi_suspend();
    return true;
}

void card_prov_stop(void) {
    ESP_LOGI(TAG, "card_prov_stop 调用(active=%d ap_started=%d)",
             (int)s_prov.active, (int)s_prov.wifi_ap_started);
    if (!s_prov.active && !s_prov.wifi_ap_started) return;
    s_prov.active = false; // 先摘除活动标志:AP_STOP 事件不应再恢复广播
    // 蓝牙栈常驻不卸载,只静默(停止广播/断开连接);下次配网直接复用
    card_blufi_suspend();
    if (s_prov.server) {
        httpd_stop(s_prov.server);
        s_prov.server = NULL;
    }
    if (s_prov.wifi_ap_started) {
        esp_wifi_stop();
        s_prov.wifi_ap_started = false;
        card_net_mark_wifi_stopped(); // AP 停止连带 Wi-Fi 全停,同步标志
    }
    if (s_prov.ap_netif_ready) {
        // AP netif 已随 esp_wifi_stop 失效,销毁避免下次启动残留
        esp_netif_destroy(s_prov.ap_netif);
        s_prov.ap_netif = NULL;
        s_prov.ap_netif_ready = false;
    }
    if (s_prov.shutdown_timer) {
        esp_timer_delete(s_prov.shutdown_timer);
        s_prov.shutdown_timer = NULL;
    }
    s_prov.active = false;
    ESP_LOGI(TAG, "配网模式已退出,恢复 STA");
}

// ---------------------------------------------------------------------------
// 配网 worker:生命周期重活(热点/HTTP/BluFi)统一在此执行,
// 按键回调与页面只投递异步命令,不在 3.5KB 的 app_main 栈里跑重链路。
// ---------------------------------------------------------------------------
typedef enum {
    PROV_WORK_START,       // 进入配网(card_prov_start)
    PROV_WORK_STOP_RESUME, // 退出配网并恢复联网(card_prov_stop + resume)
} prov_work_t;

static QueueHandle_t s_work_queue;

static void prov_worker_task(void *arg) {
    (void)arg;
    prov_work_t work;
    for (;;) {
        if (xQueueReceive(s_work_queue, &work, portMAX_DELAY) != pdTRUE) continue;
        if (work == PROV_WORK_START) {
            if (!card_prov_start()) {
                ESP_LOGE(TAG, "进入配网模式失败(状态码 %d)", card_prov_state());
            }
        } else {
            ESP_LOGI(TAG, "worker:收到退出配网请求(按键/网页关闭)");
            card_prov_stop();
            card_net_resume_after_provisioning();
        }
    }
}

void card_prov_init(void) {
    if (s_work_queue) return;
    s_work_queue = xQueueCreate(4, sizeof(prov_work_t));
    if (!s_work_queue) {
        ESP_LOGE(TAG, "配网命令队列创建失败");
        return;
    }
    if (xTaskCreate(prov_worker_task, "prov_worker", PROV_WORKER_STACK_SIZE,
                    NULL, 4, NULL) != pdPASS) {
        ESP_LOGE(TAG, "配网 worker 任务创建失败");
        vQueueDelete(s_work_queue);
        s_work_queue = NULL;
    }
}

static bool prov_work_enqueue(prov_work_t work) {
    if (!s_work_queue) return false;
    return xQueueSend(s_work_queue, &work, 0) == pdTRUE;
}

void card_prov_request_start(void) {
    if (!prov_work_enqueue(PROV_WORK_START)) {
        ESP_LOGE(TAG, "配网启动请求入队失败");
    }
}

void card_prov_request_stop_resume(void) {
    if (!prov_work_enqueue(PROV_WORK_STOP_RESUME)) {
        ESP_LOGE(TAG, "配网退出请求入队失败");
    }
}
