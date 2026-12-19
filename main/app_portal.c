#include "app_portal.h"
#include "app_wifi_ntp.h"
#include "app_settings.h"
#include "app_wifi_mic.h"
#include "bsp_display.h"
#include "cJSON.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "lwip/sockets.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "app_portal";

static httpd_handle_t s_httpd = NULL;
static volatile bool s_dns_running = false;

static const char PORTAL_HTML[] =
    "<!doctype html><html lang='zh'><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>ESP32 Wi-Fi 麦克风配网</title>"
    "<style>body{background:#0b1018;color:#f1f5f9;font-family:system-ui,sans-serif;padding:20px;max-width:420px;margin:auto}"
    "h2{color:#10b981;margin-top:0}.card{background:#141c28;border:1px solid #273549;border-radius:14px;padding:16px}"
    "input,select,button{width:100%;box-sizing:border-box;padding:10px;margin:8px 0;border-radius:8px;border:1px solid #273549;background:#0e1520;color:#fff;font-size:15px}"
    "button{background:#10b981;color:#052e16;font-weight:700;border:none;cursor:pointer}.sec{background:#1f2937;color:#e2e8f0}</style></head>"
    "<body><h2>ESP32 Wi-Fi 麦克风配网</h2><div class='card'>"
    "<button class='sec' onclick='scan()'>扫描附近 Wi-Fi</button>"
    "<select id='list' onchange=\"document.getElementById('ssid').value=this.value\"><option>点击扫描或手动输入</option></select>"
    "<input id='ssid' placeholder='Wi-Fi 名称 (SSID)'>"
    "<input id='pass' type='password' placeholder='Wi-Fi 密码'>"
    "<button onclick='save()'>保存并连接</button><div id='msg'></div></div>"
    "<script>"
    "async function scan(){const r=await fetch('/api/scan');const a=await r.json();const s=document.getElementById('list');s.innerHTML='';"
    "a.forEach(x=>{const o=document.createElement('option');o.value=x.ssid;o.text=x.ssid+' ('+x.rssi+'dBm)';s.appendChild(o);});"
    "if(a.length)document.getElementById('ssid').value=a[0].ssid;}"
    "async function save(){const body={ssid:document.getElementById('ssid').value,pass:document.getElementById('pass').value};"
    "const r=await fetch('/api/connect',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});"
    "document.getElementById('msg').innerText=r.ok?'已提交，正在连接...':'提交失败';}"
    "</script></body></html>";

static void dns_server_task(void *arg)
{
    (void)arg;
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(53);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 400000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(sock);
        vTaskDelete(NULL);
        return;
    }

    uint8_t buf[512];
    while (s_dns_running) {
        struct sockaddr_in client = {0};
        socklen_t clen = sizeof(client);
        int len = recvfrom(sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&client, &clen);
        if (len < 12) continue;

        int pos = 12;
        bool ptr = false;
        while (pos < len && buf[pos] != 0) {
            if ((buf[pos] & 0xC0) == 0xC0) {
                pos += 2;
                ptr = true;
                break;
            }
            pos += buf[pos] + 1;
        }
        if (!ptr) {
            if (pos >= len || buf[pos] != 0) continue;
            pos++;
        }
        int q_end = pos + 4;
        if (q_end > len || q_end + 16 > (int)sizeof(buf)) continue;

        buf[2] = 0x81; buf[3] = 0x80;
        buf[4] = 0x00; buf[5] = 0x01;
        buf[6] = 0x00; buf[7] = 0x01;
        buf[8] = 0x00; buf[9] = 0x00;
        buf[10] = 0x00; buf[11] = 0x00;
        static const uint8_t ans[16] = {
            0xC0, 0x0C, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x3C, 0x00, 0x04, 192, 168, 4, 1
        };
        memcpy(&buf[q_end], ans, sizeof(ans));
        sendto(sock, buf, q_end + sizeof(ans), 0, (struct sockaddr *)&client, clen);
    }

    close(sock);
    vTaskDelete(NULL);
}

static esp_err_t handle_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, PORTAL_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t handle_redirect(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t handle_scan(httpd_req_t *req)
{
    wifi_ap_record_t aps[16];
    uint16_t cnt = 0;
    (void)app_wifi_scan_networks(aps, 16, &cnt);

    cJSON *arr = cJSON_CreateArray();
    for (uint16_t i = 0; i < cnt; i++) {
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "ssid", (const char *)aps[i].ssid);
        cJSON_AddNumberToObject(obj, "rssi", aps[i].rssi);
        cJSON_AddItemToArray(arr, obj);
    }
    char *json = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    httpd_resp_set_type(req, "application/json");
    esp_err_t ret = httpd_resp_sendstr(req, json ? json : "[]");
    free(json);
    return ret;
}

typedef struct {
    char ssid[33];
    char pass[65];
} conn_req_t;

static void deferred_connect_task(void *arg)
{
    conn_req_t *cr = (conn_req_t *)arg;
    vTaskDelay(pdMS_TO_TICKS(350));
    app_settings_t cur;
    app_settings_get(&cur);
    (void)app_wifi_stop_portal_and_connect(cr->ssid, cr->pass, cur.tz_str, cur.tz_label, cur.ntp_server);
    free(cr);
    vTaskDelete(NULL);
}

static esp_err_t handle_connect(httpd_req_t *req)
{
    int len = req->content_len;
    if (len <= 0 || len > 512) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad body");
        return ESP_OK;
    }
    char buf[513];
    int r = httpd_req_recv(req, buf, len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "recv err");
        return ESP_OK;
    }
    buf[r] = '\0';
    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad json");
        return ESP_OK;
    }
    const cJSON *ssid_j = cJSON_GetObjectItem(root, "ssid");
    const cJSON *pass_j = cJSON_GetObjectItem(root, "pass");
    if (!ssid_j || !cJSON_IsString(ssid_j) || ssid_j->valuestring[0] == '\0') {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
        return ESP_OK;
    }

    conn_req_t *cr = (conn_req_t *)calloc(1, sizeof(conn_req_t));
    if (cr) {
        strlcpy(cr->ssid, ssid_j->valuestring, sizeof(cr->ssid));
        if (pass_j && cJSON_IsString(pass_j)) {
            strlcpy(cr->pass, pass_j->valuestring, sizeof(cr->pass));
        }
        xTaskCreate(deferred_connect_task, "portal_conn", 4096, cr, 4, NULL);
    }
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_screenshot(httpd_req_t *req)
{
    uint8_t *bmp = NULL;
    size_t bmp_len = 0;
    esp_err_t err = bsp_display_capture_bmp(&bmp, &bmp_len);
    if (err != ESP_OK || !bmp) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "capture failed");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "image/bmp");
    esp_err_t ret = httpd_resp_send(req, (const char *)bmp, (ssize_t)bmp_len);
    free(bmp);
    return ret;
}

static esp_err_t ensure_http_started(void)
{
    if (s_httpd) return ESP_OK;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.max_uri_handlers = 10;
    cfg.stack_size = 6144;
    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed");
        return ESP_FAIL;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/",                    .method = HTTP_GET,  .handler = handle_root },
        { .uri = "/api/scan",            .method = HTTP_GET,  .handler = handle_scan },
        { .uri = "/api/connect",         .method = HTTP_POST, .handler = handle_connect },
        { .uri = "/screenshot.bmp",      .method = HTTP_GET,  .handler = handle_screenshot },
        { .uri = "/generate_204",        .method = HTTP_GET,  .handler = handle_redirect },
        { .uri = "/hotspot-detect.html", .method = HTTP_GET,  .handler = handle_redirect },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }
    ESP_LOGI(TAG, "HTTP portal/debug server ready on port 80");
    return ESP_OK;
}

esp_err_t app_portal_start_http(void)
{
    return ensure_http_started();
}

esp_err_t app_portal_start(void)
{
    if (!s_dns_running) {
        s_dns_running = true;
        xTaskCreate(dns_server_task, "portal_dns", 4096, NULL, 3, NULL);
    }
    return ensure_http_started();
}

void app_portal_stop(void)
{
    s_dns_running = false;
}
