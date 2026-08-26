#include "passport_wifi.h"

#include "cJSON.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAILED_BIT    BIT1
#define WIFI_MAX_RETRIES   5
#define STARIVER_TOKEN_CAPACITY 512
#define SILICONFLOW_KEY_CAPACITY 256

static const char *TAG = "passport_wifi";
static EventGroupHandle_t s_events;
static int s_retries;
static bool s_online;
static bool s_setup_mode;
static bool s_driver_ready;
static bool s_wifi_started;
static esp_netif_t *s_ap_netif;
static httpd_handle_t s_httpd;
static TaskHandle_t s_dns_task;
static passport_wifi_status_cb_t s_status_cb;
static void *s_status_user;
static char s_token[STARIVER_TOKEN_CAPACITY];
static char s_siliconflow_api_key[SILICONFLOW_KEY_CAPACITY];

#define DNS_PORT 53
#define DNS_HEADER_SIZE 12
static char s_captive_uri[] = "http://192.168.4.1/";

static void captive_dns_task(void *arg)
{
    (void)arg;
    int socket_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if(socket_fd < 0) {
        ESP_LOGE(TAG, "Captive DNS socket failed");
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if(bind(socket_fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        ESP_LOGE(TAG, "Captive DNS bind failed");
        close(socket_fd);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    uint8_t packet[512];
    while(s_setup_mode) {
        struct sockaddr_storage source;
        socklen_t source_length = sizeof(source);
        int length = recvfrom(socket_fd, packet, sizeof(packet), 0,
                              (struct sockaddr *)&source, &source_length);
        if(length < DNS_HEADER_SIZE) continue;

        size_t question_end = DNS_HEADER_SIZE;
        while(question_end < (size_t)length && packet[question_end]) {
            size_t label_length = packet[question_end];
            if(label_length > 63 || question_end + label_length + 1 >= (size_t)length) {
                question_end = (size_t)length;
                break;
            }
            question_end += label_length + 1;
        }
        question_end++;
        if(question_end + 4 > (size_t)length || question_end + 20 > sizeof(packet)) continue;

        /* Reply to every A/AAAA lookup with one A record for the portal. */
        packet[2] = 0x81;
        packet[3] = 0x80;
        packet[4] = 0;
        packet[5] = 1;
        packet[6] = 0;
        packet[7] = 1;
        packet[8] = packet[9] = packet[10] = packet[11] = 0;
        size_t out = question_end + 4;
        const uint8_t answer[] = {
            0xC0, 0x0C,             /* compressed name pointer */
            0x00, 0x01,             /* A */
            0x00, 0x01,             /* IN */
            0x00, 0x00, 0x00, 0x00,/* TTL */
            0x00, 0x04,
            192, 168, 4, 1,
        };
        memcpy(packet + out, answer, sizeof(answer));
        out += sizeof(answer);
        sendto(socket_fd, packet, out, 0, (struct sockaddr *)&source, source_length);
    }
    close(socket_fd);
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static esp_err_t configure_captive_dhcp(void)
{
    ESP_RETURN_ON_ERROR(esp_netif_dhcps_stop(s_ap_netif), TAG, "DHCP stop failed");
    uint8_t offer_dns = 0x02;
    ESP_RETURN_ON_ERROR(esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                               ESP_NETIF_DOMAIN_NAME_SERVER,
                                               &offer_dns, sizeof(offer_dns)),
                        TAG, "DHCP DNS option failed");
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ipaddr_addr("192.168.4.1");
    ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns),
                        TAG, "DHCP DNS address failed");
    ESP_RETURN_ON_ERROR(esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                                               ESP_NETIF_CAPTIVEPORTAL_URI,
                                               s_captive_uri, strlen(s_captive_uri)),
                        TAG, "DHCP captive URI failed");
    return esp_netif_dhcps_start(s_ap_netif);
}

static void notify(passport_wifi_state_t state)
{
    if(s_status_cb) s_status_cb(state, s_status_user);
}

static void copy_nvs_string(nvs_handle_t nvs, const char *key, char *dst, size_t capacity)
{
    size_t length = capacity;
    if(nvs_get_str(nvs, key, dst, &length) != ESP_OK) dst[0] = '\0';
}

static void load_config(char *ssid, size_t ssid_capacity, char *password, size_t password_capacity)
{
    nvs_handle_t nvs = 0;
    if(nvs_open("passport", NVS_READONLY, &nvs) != ESP_OK) return;
    copy_nvs_string(nvs, "ssid", ssid, ssid_capacity);
    copy_nvs_string(nvs, "password", password, password_capacity);
    copy_nvs_string(nvs, "token", s_token, sizeof(s_token));
    copy_nvs_string(nvs, "sf_api_key", s_siliconflow_api_key,
                    sizeof(s_siliconflow_api_key));
    nvs_close(nvs);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if(base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    }
    else if(base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_online = false;
        if(s_retries++ < WIFI_MAX_RETRIES) esp_wifi_connect();
        else xEventGroupSetBits(s_events, WIFI_FAILED_BIT);
    }
    else if(base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Wi-Fi connected, IP=" IPSTR, IP2STR(&event->ip_info.ip));
        s_retries = 0;
        s_online = true;
        xEventGroupSetBits(s_events, WIFI_CONNECTED_BIT);
    }
}

static void url_decode(char *dst, size_t capacity, const char *src, size_t length)
{
    size_t out = 0;
    for(size_t i = 0; i < length && out + 1 < capacity; i++) {
        if(src[i] == '+') dst[out++] = ' ';
        else if(src[i] == '%' && i + 2 < length && isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = {src[i + 1], src[i + 2], 0};
            dst[out++] = (char)strtoul(hex, NULL, 16);
            i += 2;
        }
        else dst[out++] = src[i];
    }
    dst[out] = '\0';
}

static bool form_value(const char *body, const char *name, char *dst, size_t capacity)
{
    char prefix[48];
    snprintf(prefix, sizeof(prefix), "%s=", name);
    const char *start = strstr(body, prefix);
    if(!start || (start != body && start[-1] != '&')) return false;
    start += strlen(prefix);
    const char *end = strchr(start, '&');
    if(!end) end = start + strlen(start);
    url_decode(dst, capacity, start, (size_t)(end - start));
    return true;
}

static void trim_ascii_whitespace(char *value)
{
    char *start = value;
    while(*start && isspace((unsigned char)*start)) start++;
    if(start != value) memmove(value, start, strlen(start) + 1);
    size_t length = strlen(value);
    while(length && isspace((unsigned char)value[length - 1])) value[--length] = '\0';
}

static const char SETUP_HTML[] =
    "<!doctype html><html lang='zh-CN'><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>AI Passport 配置</title><style>body{font-family:-apple-system,sans-serif;"
    "max-width:520px;margin:32px auto;padding:0 18px;background:#f6f1ff;color:#231942}"
    "h1{color:#6d28d9}label{display:block;margin:18px 0 6px}input,select{box-sizing:border-box;"
    "width:100%;padding:13px;border:1px solid #c4b5fd;border-radius:10px;font-size:16px}"
    "button{margin-top:22px;width:100%;padding:14px;border:0;border-radius:10px;"
    "background:#7c3aed;color:white;font-size:17px}.tip{font-size:13px;color:#6b7280}"
    ".refresh,.copy{width:auto;padding:6px 10px;margin:0 0 0 8px;font-size:13px}"
    ".credential{margin-top:22px;padding:14px;border:1px solid #ddd6fe;border-radius:12px;background:#fff}"
    ".credential label{margin-top:0}.urlrow{display:flex;align-items:center;margin:8px 0}"
    ".urlrow input{font-size:13px;padding:9px}.urlrow .copy{flex:none;margin-top:0}.hidden{display:none}</style>"
    "<h1>AI Passport 配网</h1><p>选择附近的 2.4GHz Wi-Fi，并填写两个必需的服务凭据。保存后工牌会自动重启并直连渡星河。</p>"
    "<form id='form' method='post' action='/save'><label>附近的 Wi-Fi "
    "<button class='refresh' type='button' onclick='scan()'>重新扫描</button></label>"
    "<select id='networks' required><option value=''>正在扫描…</option></select>"
    "<div id='manualBox' class='hidden'><label>隐藏网络名称</label>"
    "<input id='manual' maxlength='32'></div><input id='ssid' name='ssid' type='hidden'>"
    "<label>Wi-Fi 密码</label><input name='password' type='password' maxlength='64'>"
    "<div class='credential'><label>Stariver Token（必填）</label>"
    "<input name='token' type='password' maxlength='500' required autocomplete='off'>"
    "<div class='tip'>建议复制下面的网址，在电脑浏览器打开并登录渡星河。按 F12 打开开发者工具，进入 Application/应用 → Local Storage → https://stariver.me，复制 accessToken 的值（不要复制引号）。不要把 Token 发给他人。</div>"
    "<div class='urlrow'><input id='stariverUrl' value='https://stariver.me/' readonly>"
    "<button class='copy' type='button' onclick=\"copyUrl('stariverUrl')\">复制网址</button></div></div>"
    "<div class='credential'><label>SiliconFlow API Key（必填）</label>"
    "<input name='siliconflow_key' type='password' maxlength='255' required autocomplete='off'>"
    "<div class='tip'>建议复制下面的网址，在电脑浏览器打开并登录硅基流动，在 API 密钥页面创建并复制以 sk- 开头的 Key。不要把 Key 发给他人。</div>"
    "<div class='urlrow'><input id='siliconflowUrl' value='https://cloud.siliconflow.cn/account/ak' readonly>"
    "<button class='copy' type='button' onclick=\"copyUrl('siliconflowUrl')\">复制网址</button></div></div>"
    "<p class='tip'>凭据会保存在设备 NVS 中。配网热点为临时本地网络，请在可信环境中完成设置。</p>"
    "<button>保存并重启</button></form><p id='status' class='tip'></p>"
    "<script>const n=document.getElementById('networks'),m=document.getElementById('manual'),"
    "mb=document.getElementById('manualBox'),s=document.getElementById('ssid'),st=document.getElementById('status');"
    "function changed(){mb.className=n.value==='__manual__'?'':'hidden'}n.onchange=changed;"
    "async function scan(){n.innerHTML='<option value=\"\">正在扫描…</option>';st.textContent='正在搜索附近网络';"
    "try{const r=await fetch('/scan',{cache:'no-store'}),a=await r.json();n.innerHTML='';"
    "a.forEach(x=>{const o=document.createElement('option');o.value=x.ssid;"
    "const bars=x.rssi>-55?'信号强':x.rssi>-70?'信号中':'信号弱';o.textContent=x.ssid+' · '+bars+(x.open?' · 无密码':'');n.appendChild(o)});"
    "const o=document.createElement('option');o.value='__manual__';o.textContent='其他 / 隐藏网络…';n.appendChild(o);"
    "st.textContent=a.length?'已找到 '+a.length+' 个网络':'未找到网络，请重新扫描或手动输入';changed()}"
    "catch(e){n.innerHTML='<option value=\"__manual__\">手动输入网络…</option>';st.textContent='扫描失败，请手动输入';changed()}}"
    "function copyUrl(id){const v=document.getElementById(id).value;"
    "if(navigator.clipboard&&window.isSecureContext){navigator.clipboard.writeText(v).then(()=>alert('网址已复制，请在电脑浏览器打开'))}"
    "else{const t=document.createElement('textarea');t.value=v;document.body.appendChild(t);t.select();document.execCommand('copy');t.remove();alert('网址已复制，请在电脑浏览器打开')}}"
    "document.getElementById('form').onsubmit=e=>{s.value=n.value==='__manual__'?m.value:n.value;"
    "if(!s.value){e.preventDefault();alert('请选择或输入 Wi-Fi 名称')}};scan();</script></html>";

static esp_err_t setup_get(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, SETUP_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t scan_get(httpd_req_t *req)
{
    wifi_scan_config_t config = {
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&config, true);
    if(err != ESP_OK) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "scan failed");

    uint16_t count = 0;
    ESP_RETURN_ON_ERROR(esp_wifi_scan_get_ap_num(&count), TAG, "scan count failed");
    if(count > 30) count = 30;
    wifi_ap_record_t *records = count ? calloc(count, sizeof(*records)) : NULL;
    if(count && !records) return httpd_resp_send_500(req);
    if(count) {
        err = esp_wifi_scan_get_ap_records(&count, records);
        if(err != ESP_OK) { free(records); return httpd_resp_send_500(req); }
    }

    cJSON *array = cJSON_CreateArray();
    if(!array) { free(records); return httpd_resp_send_500(req); }
    for(uint16_t i = 0; i < count; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if(!ssid[0]) continue;
        bool duplicate = false;
        for(uint16_t j = 0; j < i; j++) {
            if(strcmp(ssid, (const char *)records[j].ssid) == 0) { duplicate = true; break; }
        }
        if(duplicate) continue;
        cJSON *item = cJSON_CreateObject();
        if(!item) continue;
        cJSON_AddStringToObject(item, "ssid", ssid);
        cJSON_AddNumberToObject(item, "rssi", records[i].rssi);
        cJSON_AddBoolToObject(item, "open", records[i].authmode == WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(array, item);
    }
    free(records);
    char *json = cJSON_PrintUnformatted(array);
    cJSON_Delete(array);
    if(!json) return httpd_resp_send_500(req);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_type(req, "application/json");
    err = httpd_resp_sendstr(req, json);
    cJSON_free(json);
    return err;
}

static esp_err_t setup_save(httpd_req_t *req)
{
    if(req->content_len <= 0 || req->content_len > 2400) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid form");
    }
    char *body = calloc(1, (size_t)req->content_len + 1);
    if(!body) return httpd_resp_send_500(req);
    int received = 0;
    while(received < req->content_len) {
        int n = httpd_req_recv(req, body + received, req->content_len - received);
        if(n <= 0) { free(body); return ESP_FAIL; }
        received += n;
    }

    char ssid[33] = {0};
    char password[65] = {0};
    char token[sizeof(s_token)] = {0};
    char siliconflow_key[sizeof(s_siliconflow_api_key)] = {0};
    bool has_ssid = form_value(body, "ssid", ssid, sizeof(ssid));
    form_value(body, "password", password, sizeof(password));
    bool has_token = form_value(body, "token", token, sizeof(token));
    bool has_siliconflow_key = form_value(body, "siliconflow_key", siliconflow_key,
                                          sizeof(siliconflow_key));
    memset(body, 0, (size_t)req->content_len + 1);
    free(body);
    trim_ascii_whitespace(ssid);
    trim_ascii_whitespace(token);
    trim_ascii_whitespace(siliconflow_key);
    const char *validation_error = NULL;
    if(!has_ssid || !ssid[0]) validation_error = "SSID required";
    else if(!has_token || !token[0]) validation_error = "Stariver Token required";
    else if(!has_siliconflow_key || !siliconflow_key[0]) {
        validation_error = "SiliconFlow API Key required";
    }
    if(validation_error) {
        memset(password, 0, sizeof(password));
        memset(token, 0, sizeof(token));
        memset(siliconflow_key, 0, sizeof(siliconflow_key));
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, validation_error);
    }

    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open("passport", NVS_READWRITE, &nvs);
    if(err == ESP_OK) err = nvs_set_str(nvs, "ssid", ssid);
    if(err == ESP_OK) err = nvs_set_str(nvs, "password", password);
    if(err == ESP_OK) err = nvs_set_str(nvs, "token", token);
    if(err == ESP_OK) err = nvs_set_str(nvs, "sf_api_key", siliconflow_key);
    if(err == ESP_OK) err = nvs_commit(nvs);
    if(nvs) nvs_close(nvs);
    memset(password, 0, sizeof(password));
    memset(token, 0, sizeof(token));
    memset(siliconflow_key, 0, sizeof(siliconflow_key));
    if(err != ESP_OK) return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_sendstr(req, "<meta charset='utf-8'><h2>已保存，工牌正在重启…</h2>");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static esp_err_t start_setup_portal(void)
{
    s_setup_mode = true;
    notify(PASSPORT_WIFI_SETUP);
    if(!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_config_t ap = {0};
    strlcpy((char *)ap.ap.ssid, "AI-Passport-Setup", sizeof(ap.ap.ssid));
    ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    if(!s_wifi_started) {
        ESP_ERROR_CHECK(esp_wifi_start());
        s_wifi_started = true;
    }
    ESP_RETURN_ON_ERROR(configure_captive_dhcp(), TAG, "Captive DHCP setup failed");

    if(!s_httpd) {
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.stack_size = 6144;
        config.max_uri_handlers = 8;
        config.uri_match_fn = httpd_uri_match_wildcard;
        ESP_RETURN_ON_ERROR(httpd_start(&s_httpd, &config), TAG, "HTTP portal start failed");
        const httpd_uri_t root = {.uri = "/", .method = HTTP_GET, .handler = setup_get};
        const httpd_uri_t scan = {.uri = "/scan", .method = HTTP_GET, .handler = scan_get};
        const httpd_uri_t save = {.uri = "/save", .method = HTTP_POST, .handler = setup_save};
        const httpd_uri_t captive = {.uri = "/*", .method = HTTP_GET, .handler = setup_get};
        httpd_register_uri_handler(s_httpd, &root);
        httpd_register_uri_handler(s_httpd, &scan);
        httpd_register_uri_handler(s_httpd, &save);
        httpd_register_uri_handler(s_httpd, &captive);
    }
    if(!s_dns_task) xTaskCreate(captive_dns_task, "captive_dns", 3072, NULL, 4, &s_dns_task);
    ESP_LOGI(TAG, "Open setup AP ready: AI-Passport-Setup / captive portal 192.168.4.1");
    return ESP_OK;
}

static void sync_clock(void)
{
    if(esp_sntp_enabled()) esp_sntp_stop();
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    for(int i = 0; i < 20; i++) {
        time_t now;
        time(&now);
        if(now > 1700000000) return;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ESP_LOGW(TAG, "SNTP did not synchronize before timeout");
}

esp_err_t passport_wifi_connect(passport_wifi_status_cb_t cb, void *user)
{
    s_status_cb = cb;
    s_status_user = user;
    notify(PASSPORT_WIFI_CONNECTING);

    esp_err_t err = nvs_flash_init();
    if(err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "NVS init failed");

    char ssid[33] = {0};
    char password[65] = {0};
    load_config(ssid, sizeof(ssid), password, sizeof(password));

    ESP_ERROR_CHECK(esp_netif_init());
    err = esp_event_loop_create_default();
    if(err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    esp_netif_create_default_wifi_sta();
    s_events = xEventGroupCreate();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Wi-Fi driver init failed");
    s_driver_ready = true;
    esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL, NULL);
    esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL, NULL);

    if(!ssid[0] || !s_token[0] || !s_siliconflow_api_key[0]) {
        return start_setup_portal();
    }

    wifi_config_t station = {0};
    strlcpy((char *)station.sta.ssid, ssid, sizeof(station.sta.ssid));
    strlcpy((char *)station.sta.password, password, sizeof(station.sta.password));
    station.sta.threshold.authmode = WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &station));
    ESP_ERROR_CHECK(esp_wifi_start());
    s_wifi_started = true;
    memset(password, 0, sizeof(password));

    EventBits_t bits = xEventGroupWaitBits(s_events, WIFI_CONNECTED_BIT | WIFI_FAILED_BIT,
                                           pdFALSE, pdFALSE, pdMS_TO_TICKS(20000));
    if(bits & WIFI_CONNECTED_BIT) {
        notify(PASSPORT_WIFI_ONLINE);
        sync_clock();
        return ESP_OK;
    }
    notify(PASSPORT_WIFI_FAILED);
    return start_setup_portal();
}

bool passport_wifi_is_online(void) { return s_online; }
bool passport_wifi_is_setup_mode(void) { return s_setup_mode; }
const char *passport_wifi_stariver_token(void) { return s_token; }
const char *passport_wifi_siliconflow_api_key(void) { return s_siliconflow_api_key; }

void passport_wifi_reset_credentials(void)
{
    nvs_handle_t nvs;
    if(nvs_open("passport", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_erase_key(nvs, "ssid");
        nvs_erase_key(nvs, "password");
        nvs_erase_key(nvs, "token");
        nvs_erase_key(nvs, "sf_api_key");
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    if(s_driver_ready) esp_wifi_stop();
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
}
