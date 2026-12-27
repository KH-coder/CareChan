#include "carechan.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>

#include <hal/board/hal_bridge.h>
#include <hal/hal.h>
#include <jpg/image_to_jpeg.h>
#include <stackchan/stackchan.h>
#include <apps/common/reminder/reminder.h>
#include <wifi_manager.h>
#include <ssid_manager.h>
#include <settings.h>
#include "env_config.h"

static const char* TAG = "CareChan";
static const char* NVS_NS = "carechan";

static bool g_sos = false;
static bool g_sos_dirty = false;
static bool g_sos_clear = false;
static char g_sos_at[32] = "";
static char g_weather[48] = "--";
static uint32_t g_press_ms = 0;
static bool g_holding = false;
static httpd_handle_t g_httpd = nullptr;

static uint32_t now_ms()
{
    return GetHAL().millis();
}

static void load_sos()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    size_t n = sizeof(g_sos_at);
    if (nvs_get_str(h, "sos_at", g_sos_at, &n) == ESP_OK && g_sos_at[0]) {
        g_sos = true;
    }
    nvs_close(h);
}

static void save_sos()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_str(h, "sos_at", g_sos_at);
    nvs_commit(h);
    nvs_close(h);
}

static void erase_sos()
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_erase_key(h, "sos_at");
    nvs_commit(h);
    nvs_close(h);
}

static void paint_sos_led()
{
    if (!g_sos) {
        return;
    }
    GetHAL().showRgbColor(168, 0, 0);
    LvglLockGuard lock;
    GetStackChan().leftNeonLight().setColor(168, 0, 0);
    GetStackChan().rightNeonLight().setColor(168, 0, 0);
}

void carechan_trigger_sos()
{
    time_t t = time(nullptr);
    struct tm tm_now;
    localtime_r(&t, &tm_now);
    snprintf(g_sos_at, sizeof(g_sos_at), "%02d:%02d:%02d", tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);
    g_sos = true;
    g_sos_clear = false;
    g_sos_dirty = true;  // ponytail: persist from carechan task; head-touch stack is in PSRAM
    paint_sos_led();
    ESP_LOGW(TAG, "SOS %s", g_sos_at);
}

static void carechan_clear_sos()
{
    g_sos = false;
    g_sos_at[0] = 0;
    g_sos_dirty = false;
    g_sos_clear = true;  // ponytail: erase NVS from carechan task; httpd stack is small
    GetHAL().showRgbColor(0, 0, 0);
    LvglLockGuard lock;
    GetStackChan().leftNeonLight().setColor(0, 0, 0);
    GetStackChan().rightNeonLight().setColor(0, 0, 0);
    ESP_LOGW(TAG, "SOS cleared");
}

static bool capture_jpeg(uint8_t** jpg, size_t* jpg_len)
{
    auto* camera = hal_bridge::board_get_camera();
    if (!camera) {
        return false;
    }
    if (!camera->StreamCaptures()) {
        return false;
    }
    auto lock = camera->TryLockFrame();
    if (!lock.owns_lock() || !camera->GetFrameData() || camera->GetFrameSize() == 0) {
        return false;
    }
    return image_to_jpeg(const_cast<uint8_t*>(camera->GetFrameData()), camera->GetFrameSize(),
                         camera->GetFrameWidth(), camera->GetFrameHeight(), camera->GetFrameFormat(), 70, jpg,
                         jpg_len);
}

static std::string status_json()
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "sos", g_sos);
    cJSON_AddStringToObject(root, "sos_at", g_sos_at);
    cJSON_AddNumberToObject(root, "battery", GetHAL().getBatteryLevel());
    cJSON_AddBoolToObject(root, "charging", GetHAL().isBatteryCharging());
    auto& wifi = WifiManager::GetInstance();
    cJSON_AddBoolToObject(root, "wifi", wifi.IsConnected());
    cJSON_AddStringToObject(root, "ip", wifi.GetIpAddress().c_str());
    cJSON_AddStringToObject(root, "weather", g_weather);  // filled by dashboard JS; device skips HKO HTTPS
    {
        LvglLockGuard lock;
        auto& motion = GetStackChan().motion();
        cJSON_AddNumberToObject(root, "yaw", motion.yawServo().getCurrentAngle() / 10);
        cJSON_AddNumberToObject(root, "pitch", motion.pitchServo().getCurrentAngle() / 10);
    }

    cJSON* reminders = cJSON_AddArrayToObject(root, "reminders");
    for (const auto& r : tools::get_active_reminders()) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "id", r.id);
        cJSON_AddNumberToObject(item, "duration_ms", r.durationMs);
        cJSON_AddStringToObject(item, "message", r.message.c_str());
        cJSON_AddBoolToObject(item, "repeat", r.repeat);
        cJSON_AddItemToArray(reminders, item);
    }

    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed ? printed : "{}";
    cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

extern const char _binary_dashboard_html_start[];
extern const char _binary_dashboard_html_end[];

static esp_err_t handle_root(httpd_req_t* req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    return httpd_resp_send(req, _binary_dashboard_html_start,
                           _binary_dashboard_html_end - _binary_dashboard_html_start - 1);
}

static esp_err_t handle_photo(httpd_req_t* req)
{
    uint8_t* jpg = nullptr;
    size_t len = 0;
    if (!capture_jpeg(&jpg, &len)) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "camera");
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, reinterpret_cast<const char*>(jpg), len);
    free(jpg);
    return err;
}

static esp_err_t handle_status(httpd_req_t* req)
{
    auto json = status_json();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_send(req, json.c_str(), json.size());
}

static esp_err_t handle_sos(httpd_req_t* req)
{
    carechan_trigger_sos();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_sos_clear(httpd_req_t* req)
{
    carechan_clear_sos();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static int query_int(httpd_req_t* req, const char* key, int fallback)
{
    char query[48], val[8];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK) {
        return fallback;
    }
    if (httpd_query_key_value(query, key, val, sizeof(val)) != ESP_OK) {
        return fallback;
    }
    return atoi(val);
}

static int clamp_int(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static esp_err_t handle_head(httpd_req_t* req)
{
    int yaw = clamp_int(query_int(req, "yaw", 0), -128, 128);
    int pitch = clamp_int(query_int(req, "pitch", 0), 0, 90);
    bool home = query_int(req, "home", 0) != 0;
    LvglLockGuard lock;
    auto& motion = GetStackChan().motion();
    motion.setModifyLock(!home);  // ponytail: lock so idle motion does not undo a manual look
    motion.moveWithSpeed(yaw * 10, pitch * 10, 150);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static bool read_json(httpd_req_t* req, cJSON** out)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        return false;
    }
    char buf[513];
    int got = 0;
    while (got < req->content_len) {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0) {
            return false;
        }
        got += n;
    }
    buf[got] = 0;
    *out = cJSON_Parse(buf);
    return *out != nullptr;
}

static esp_err_t handle_reminder_add(httpd_req_t* req)
{
    cJSON* root = nullptr;
    if (!read_json(req, &root)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json");
        return ESP_FAIL;
    }
    cJSON* duration = cJSON_GetObjectItem(root, "duration");
    cJSON* message = cJSON_GetObjectItem(root, "message");
    cJSON* repeat = cJSON_GetObjectItem(root, "repeat");
    int sec = cJSON_IsNumber(duration) ? duration->valueint : 0;
    std::string msg = cJSON_IsString(message) ? message->valuestring : "提醒";
    bool rep = cJSON_IsTrue(repeat);
    cJSON_Delete(root);
    if (sec < 1 || sec > 86400) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "duration");
        return ESP_FAIL;
    }
    int id = tools::create_reminder(static_cast<uint32_t>(sec) * 1000, msg, rep);
    char resp[48];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"id\":%d}", id);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, resp);
}

static esp_err_t handle_reminder_stop(httpd_req_t* req)
{
    cJSON* root = nullptr;
    if (!read_json(req, &root)) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "json");
        return ESP_FAIL;
    }
    cJSON* id = cJSON_GetObjectItem(root, "id");
    int rid = cJSON_IsNumber(id) ? id->valueint : -1;
    cJSON_Delete(root);
    tools::stop_reminder(rid);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static void start_httpd()
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.lru_purge_enable = true;
    config.max_uri_handlers = 10;
    config.stack_size = 4096;
    config.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;  // ponytail: keep internal RAM for XiaoZhi TLS
    esp_err_t err = httpd_start(&g_httpd, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd start failed: %s", esp_err_to_name(err));
        g_httpd = nullptr;
        return;
    }
    const httpd_uri_t uris[] = {
        {.uri = "/", .method = HTTP_GET, .handler = handle_root, .user_ctx = nullptr},
        {.uri = "/photo", .method = HTTP_GET, .handler = handle_photo, .user_ctx = nullptr},
        {.uri = "/api/status", .method = HTTP_GET, .handler = handle_status, .user_ctx = nullptr},
        {.uri = "/api/sos", .method = HTTP_POST, .handler = handle_sos, .user_ctx = nullptr},
        {.uri = "/api/sos/clear", .method = HTTP_POST, .handler = handle_sos_clear, .user_ctx = nullptr},
        {.uri = "/api/head", .method = HTTP_POST, .handler = handle_head, .user_ctx = nullptr},
        {.uri = "/api/reminders", .method = HTTP_POST, .handler = handle_reminder_add, .user_ctx = nullptr},
        {.uri = "/api/reminders/stop", .method = HTTP_POST, .handler = handle_reminder_stop, .user_ctx = nullptr},
    };
    for (const auto& uri : uris) {
        httpd_register_uri_handler(g_httpd, &uri);
    }
    ESP_LOGI(TAG, "dashboard on :80");
    esp_wifi_set_ps(WIFI_PS_NONE);  // ponytail: LAN dashboard needs the radio awake
}

static void carechan_task(void*)
{
    load_sos();
    GetHAL().onHeadPetGesture.connect([](HeadPetGesture g) {
        if (g == HeadPetGesture::Press) {
            g_press_ms = now_ms();
            g_holding = true;
        } else if (g == HeadPetGesture::SwipeForward || g == HeadPetGesture::SwipeBackward) {
            g_holding = false;
        } else if (g == HeadPetGesture::Release) {
            if (g_holding && now_ms() - g_press_ms >= 3000) {
                carechan_trigger_sos();
            }
            g_holding = false;
        }
    });

    bool http_started = false;
    while (true) {
        // ponytail: wait until XiaoZhi is idle so OTA/MQTT TLS still has internal RAM
        if (!http_started && hal_bridge::is_xiaozhi_idle()) {
            start_httpd();
            http_started = g_httpd != nullptr;
        }
        // ponytail: skip weather HTTPS until xiaozhi is idle so boot TLS keeps internal RAM
        if (g_sos_clear) {
            erase_sos();
            g_sos_clear = false;
        }
        if (g_sos_dirty) {
            save_sos();
            g_sos_dirty = false;
        }
        if (g_sos) {
            paint_sos_led();
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void carechan_apply_env()
{
    if (CARECHAN_WIFI_SSID[0]) {
        SsidManager::GetInstance().AddSsid(CARECHAN_WIFI_SSID, CARECHAN_WIFI_PASSWORD);
    }
    if (CARECHAN_OTA_URL[0]) {
        Settings settings("wifi", true);
        settings.SetString("ota_url", CARECHAN_OTA_URL);
    }
}

void carechan_start()
{
    // ponytail: 4KB internal stack; larger stacks starve XiaoZhi TLS, PSRAM stacks cannot touch NVS
    xTaskCreatePinnedToCore(carechan_task, "carechan", 4096, nullptr, 3, nullptr, 0);
}
