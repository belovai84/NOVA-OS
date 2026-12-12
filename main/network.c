#include "network.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

enum { OFFLINE, CONNECTING, ONLINE, FAILED };
enum { OPEN_SETUP = 1, STOP_SETUP = 2, LOST_IP = 4, GOT_IP = 8, TRY_NETWORK = 16 };
enum { PORTAL_CLOSED, PORTAL_READY, PORTAL_CONNECTING, PORTAL_RETRY, PORTAL_CONNECTED, PORTAL_ERROR };

static atomic_int state, portal_state;
static atomic_bool needs_setup;
static char code[13], name[20];
static TaskHandle_t network_task;
static QueueHandle_t submissions;
static esp_netif_t *setup_interface;
static httpd_handle_t server;
static wifi_config_t saved, candidate;
static int64_t portal_deadline, connection_deadline;
static bool time_started;

static const char setup_page[] =
    "<!doctype html><html lang=sv><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>Anslut NOVA</title><style>"
    "*{box-sizing:border-box}body{margin:0;background:#0b1718;color:#eef8f3;font:17px system-ui}"
    "main{max-width:29rem;margin:10vh auto;padding:24px}h1{font-size:2rem;color:#79ebd0}"
    "label,input{display:block;width:100%}label{margin-top:20px}"
    "input,button{padding:12px;border:1px solid #58716c;border-radius:10px;font:inherit}"
    "input{margin-top:6px;color:#fff;background:#142828}button{margin-top:24px;width:100%;"
    "background:#79ebd0;color:#101e1c;font-weight:650}button:disabled{opacity:.55}"
    "</style><main><h1>Anslut NOVA</h1><p>Ange namnet och lösenordet till hemmets Wi-Fi.</p>"
    "<form><label>Nätverksnamn<input id=ssid required maxlength=32 autocapitalize=none spellcheck=false></label>"
    "<label>Wi-Fi-lösenord<input id=password type=password maxlength=64 autocomplete=new-password></label>"
    "<button>Anslut</button></form><p id=status role=status></p>"
    "<script>const f=document.querySelector('form'),b=f.querySelector('button'),s=document.querySelector('#status');"
    "const wait=async()=>{try{const r=await fetch('/status',{cache:'no-store'});const d=await r.text();"
    "if(d==='online'){s.textContent='NOVA är ansluten. Du kan stänga sidan.';return}"
    "if(d==='retry'){s.textContent='Kunde inte ansluta. Kontrollera uppgifterna och försök igen.';b.disabled=false;return}"
    "setTimeout(wait,900)}catch{"
    "s.textContent='Kontrollera NOVAs skärm för att se om anslutningen lyckades.';b.disabled=false}};"
    "f.onsubmit=async e=>{e.preventDefault();b.disabled=true;s.textContent='NOVA ansluter…';"
    "try{const r=await fetch('/connect',{method:'POST',headers:{'Content-Type':'application/json'},"
    "body:JSON.stringify({ssid:f.querySelector('#ssid').value,password:f.querySelector('#password').value})});"
    "if(!r.ok)throw Error();f.querySelector('#password').value='';setTimeout(wait,800)}"
    "catch{s.textContent='Kontrollera Wi-Fi-uppgifterna och försök igen.';b.disabled=false}};</script></main></html>";

static bool setup_socket(httpd_req_t *request)
{
    struct sockaddr_in local;
    socklen_t length = sizeof(local);
    esp_netif_ip_info_t info;
    char host[24];
    return httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) == ESP_OK &&
        (!strcmp(host, "192.168.4.1") || !strcmp(host, "192.168.4.1:80")) && setup_interface && esp_netif_get_ip_info(setup_interface, &info) == ESP_OK &&
        getsockname(httpd_req_to_sockfd(request), (struct sockaddr *)&local, &length) == 0 &&
        local.sin_family == AF_INET && local.sin_addr.s_addr == info.ip.addr;
}

static esp_err_t portal_get(httpd_req_t *request)
{
    if (!setup_socket(request)) return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, NULL);
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    if (!strcmp(request->uri, "/status")) {
        int phase = portal_state;
        return httpd_resp_sendstr(request, phase == PORTAL_CONNECTED ? "online" :
                                 phase == PORTAL_RETRY ? "retry" : "waiting");
    }
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    return httpd_resp_sendstr(request, setup_page);
}

static bool flat_json_object(const char *body, size_t length)
{
    if (length < 2 || body[0] != '{' || body[length - 1] != '}') return false;
    bool quoted = false;
    for (size_t i = 1; i < length - 1; ++i) {
        char c = body[i];
        if (!c) return false;
        if (quoted && c == '\\') {
            if (++i >= length - 1 || !body[i]) return false;
        } else if (c == '"') {
            quoted = !quoted;
        } else if (!quoted && (c == '{' || c == '}' || c == '[' || c == ']')) {
            return false;
        }
    }
    return !quoted;
}

static esp_err_t portal_connect(httpd_req_t *request)
{
    if (!setup_socket(request)) return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, NULL);
    char body[640], type[32];
    int phase = portal_state;
    if ((phase != PORTAL_READY && phase != PORTAL_RETRY) || !request->content_len ||
        request->content_len >= sizeof(body) ||
        httpd_req_get_hdr_value_str(request, "Content-Type", type, sizeof(type)) != ESP_OK ||
        strcmp(type, "application/json")) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, NULL);
    }
    size_t read = 0;
    while (read < request->content_len) {
        int count = httpd_req_recv(request, body + read, request->content_len - read);
        if (count <= 0) return ESP_FAIL;
        read += count;
    }
    body[read] = 0;
    if (!flat_json_object(body, read)) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, NULL);
    cJSON *json = cJSON_ParseWithOpts(body, NULL, true);
    const char *ssid = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "ssid"));
    const char *password = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(json, "password"));
    size_t ssid_length = ssid ? strlen(ssid) : 0;
    size_t password_length = password ? strlen(password) : 0;
    wifi_config_t config = {0};
    bool valid = ssid_length && ssid_length <= sizeof(config.sta.ssid) && password &&
        (!password_length || (password_length >= 8 && password_length <= sizeof(config.sta.password)));
    if (valid) {
        memcpy(config.sta.ssid, ssid, ssid_length);
        memcpy(config.sta.password, password, password_length);
    }
    cJSON_Delete(json);
    if (!valid || xQueueSend(submissions, &config, 0) != pdTRUE) {
        return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, NULL);
    }
    portal_state = PORTAL_CONNECTING;
    esp_err_t result = httpd_resp_sendstr(request, "OK");
    xTaskNotify(network_task, TRY_NETWORK, eSetBits);
    return result;
}

static bool persist_credentials(const wifi_config_t *config)
{
    nvs_handle_t handle;
    if (nvs_open("nova_user", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(handle, "wifi_sta", &config->sta, sizeof(config->sta));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}

static void connect_to(const wifi_config_t *config)
{
    esp_wifi_disconnect();
    state = config->sta.ssid[0] ? CONNECTING : OFFLINE;
    if (config->sta.ssid[0] &&
        (esp_wifi_set_config(WIFI_IF_STA, (wifi_config_t *)config) != ESP_OK ||
         esp_wifi_connect() != ESP_OK)) state = FAILED;
}

static void stop_portal(bool accepted)
{
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
    if (setup_interface) {
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_netif_destroy_default_wifi(setup_interface);
        setup_interface = NULL;
    }
    xQueueReset(submissions);
    connection_deadline = 0;
    if (accepted) {
        state = ONLINE;
        needs_setup = false;
    } else {
        connect_to(&saved);
    }
    portal_state = PORTAL_CLOSED;
}

static void start_portal(void)
{
    if (server) return;
    if (!submissions) {
        portal_state = PORTAL_ERROR;
        return;
    }
    uint8_t random_bytes[6];
    esp_fill_random(random_bytes, sizeof(random_bytes));
    for (size_t i = 0; i < sizeof(random_bytes); ++i) {
        snprintf(code + i * 2, 3, "%02x", random_bytes[i]);
    }
    wifi_config_t ap = {0};
    memcpy(ap.ap.ssid, name, strlen(name));
    ap.ap.ssid_len = strlen(name);
    memcpy(ap.ap.password, code, strlen(code));
    ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap.ap.channel = 1;
    ap.ap.max_connection = 2;
    setup_interface = esp_netif_create_default_wifi_ap();
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.max_open_sockets = 3;
    config.recv_wait_timeout = 4;
    config.lru_purge_enable = true;
    const httpd_uri_t get = {.uri = "/*", .method = HTTP_GET, .handler = portal_get};
    const httpd_uri_t post = {.uri = "/connect", .method = HTTP_POST, .handler = portal_connect};
    if (!setup_interface || esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_AP, &ap) != ESP_OK ||
        httpd_start(&server, &config) != ESP_OK ||
        httpd_register_uri_handler(server, &get) != ESP_OK ||
        httpd_register_uri_handler(server, &post) != ESP_OK) {
        stop_portal(false);
        portal_state = PORTAL_ERROR;
        return;
    }
    portal_deadline = esp_timer_get_time() + 300000000;
    portal_state = PORTAL_READY;
    ESP_LOGI("nova_network", "Wi-Fi setup portal ready");
}

static void event_received(void *arg, esp_event_base_t base, int32_t event, void *data)
{
    if (base == IP_EVENT && event == IP_EVENT_STA_GOT_IP) {
        xTaskNotify(network_task, GOT_IP, eSetBits);
    } else if (base == WIFI_EVENT && event == WIFI_EVENT_STA_DISCONNECTED) {
        xTaskNotify(network_task, LOST_IP, eSetBits);
    }
}

static void network_loop(void *arg)
{
    if (nvs_flash_init() != ESP_OK || esp_netif_init() != ESP_OK ||
        esp_event_loop_create_default() != ESP_OK || !esp_netif_create_default_wifi_sta()) {
        state = FAILED;
        portal_state = PORTAL_ERROR;
        vTaskDelete(NULL);
        return;
    }
    wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&config) != ESP_OK ||
        esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, event_received, NULL) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_received, NULL) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK || esp_wifi_start() != ESP_OK) {
        state = FAILED;
        portal_state = PORTAL_ERROR;
        vTaskDelete(NULL);
        return;
    }
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(name, sizeof(name), "NOVA-Setup-%02X%02X%02X", mac[3], mac[4], mac[5]);
    esp_wifi_get_config(WIFI_IF_STA, &saved);
    nvs_handle_t handle;
    if (nvs_open("nova_user", NVS_READONLY, &handle) == ESP_OK) {
        wifi_sta_config_t configured;
        size_t size = sizeof(configured);
        if (nvs_get_blob(handle, "wifi_sta", &configured, &size) == ESP_OK &&
            size == sizeof(configured) && configured.ssid[0]) saved.sta = configured;
        nvs_close(handle);
    }
    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK) {
        state = FAILED;
        portal_state = PORTAL_ERROR;
        vTaskDelete(NULL);
        return;
    }
    submissions = xQueueCreate(1, sizeof(wifi_config_t));
    if (saved.sta.ssid[0]) connect_to(&saved);
    else needs_setup = true;
    for (;;) {
        uint32_t commands = 0;
        xTaskNotifyWait(0, UINT32_MAX, &commands, server ? pdMS_TO_TICKS(200) : portMAX_DELAY);
        int64_t now = esp_timer_get_time();
        if (commands & STOP_SETUP) {
            if (server) stop_portal(portal_state == PORTAL_CONNECTED);
            continue;
        }
        if (commands & OPEN_SETUP) start_portal();
        if (server && (commands & TRY_NETWORK) && xQueueReceive(submissions, &candidate, 0) == pdTRUE) {
            connect_to(&candidate);
            connection_deadline = now + 18000000;
            portal_deadline = now + 300000000;
            continue;
        }
        if (commands & GOT_IP) {
            if (server && portal_state == PORTAL_CONNECTING && connection_deadline) {
                wifi_ap_record_t network;
                if (esp_wifi_sta_get_ap_info(&network) == ESP_OK &&
                    !memcmp(network.ssid, candidate.sta.ssid, sizeof(candidate.sta.ssid))) {
                    if (persist_credentials(&candidate)) {
                        saved = candidate;
                        portal_state = PORTAL_CONNECTED;
                        portal_deadline = now + 3500000;
                    } else {
                        esp_wifi_disconnect();
                        portal_state = PORTAL_RETRY;
                    }
                    connection_deadline = 0;
                }
            } else {
                state = ONLINE;
            }
            if (!time_started) {
                esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("time.cloudflare.com");
                time_started = esp_netif_sntp_init(&time_config) == ESP_OK;
            }
        } else if ((commands & LOST_IP) && !server && saved.sta.ssid[0]) {
            state = CONNECTING;
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_wifi_connect();
        }
        if (server && now >= portal_deadline) {
            stop_portal(portal_state == PORTAL_CONNECTED);
        } else if (server && connection_deadline && now >= connection_deadline) {
            connection_deadline = 0;
            esp_wifi_disconnect();
            portal_state = PORTAL_RETRY;
        }
    }
}

void nova_network_init(void)
{
    if (xTaskCreate(network_loop, "nova_network", 5120, NULL, 4, &network_task) != pdPASS) {
        state = FAILED;
        portal_state = PORTAL_ERROR;
    }
}

void nova_network_pair(void)
{
    if (network_task && state != FAILED) xTaskNotify(network_task, OPEN_SETUP, eSetBits);
}

void nova_network_cancel_setup(void)
{
    if (network_task && state != FAILED) xTaskNotify(network_task, STOP_SETUP, eSetBits);
}

void nova_network_status(char *text, size_t size)
{
    if (nova_network_online()) {
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            snprintf(text, size, "Wi-Fi anslutet\n%.28s\nSignal: %d dBm", (char *)ap.ssid, ap.rssi);
        } else {
            snprintf(text, size, "Wi-Fi anslutet");
        }
    } else {
        snprintf(text, size, "%s", state == CONNECTING ? "Wi-Fi ansluter…" :
                 state == FAILED ? "Kommunikationsfel" : "Wi-Fi offline");
    }
}

bool nova_network_online(void)
{
    int phase = portal_state;
    return (phase == PORTAL_CLOSED || phase == PORTAL_ERROR) && state == ONLINE;
}

bool nova_network_needs_setup(void)
{
    return needs_setup;
}

bool nova_network_pairing_qr(char *text, size_t size)
{
    int phase = portal_state;
    if (phase != PORTAL_READY && phase != PORTAL_CONNECTING && phase != PORTAL_RETRY &&
        phase != PORTAL_CONNECTED) return false;
    int length = snprintf(text, size, "WIFI:T:WPA;S:%s;P:%s;;", name, code);
    return length > 0 && (size_t)length < size;
}

const char *nova_network_setup_hint(void)
{
    switch (portal_state) {
    case PORTAL_READY: return "Skanna med kameran\nÖppna http://192.168.4.1";
    case PORTAL_CONNECTING: return "Ansluter till hemmets Wi-Fi…";
    case PORTAL_RETRY: return "Kunde inte ansluta. Försök igen.";
    case PORTAL_CONNECTED: return "Wi-Fi anslutet";
    case PORTAL_ERROR: return "Kunde inte starta Wi-Fi-guiden";
    default: return "Starta Wi-Fi-guiden";
    }
}
