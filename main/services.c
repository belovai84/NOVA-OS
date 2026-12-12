#include "services.h"

#include <stdio.h>
#include <string.h>
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

enum { RESPONSE_MAX = 4096 };
static const struct {
    const char *name;
    const char *coordinates;
} cities[] = {
    {"Stockholm", "latitude=59.3293&longitude=18.0686"},
    {"Göteborg", "latitude=57.7089&longitude=11.9746"},
    {"Malmö", "latitude=55.6050&longitude=13.0038"},
    {"Umeå", "latitude=63.8258&longitude=20.2630"},
};

static char forecast[240] = "Välj ort och tryck Hämta.";
static SemaphoreHandle_t weather_lock;
static TaskHandle_t weather_task;

static const char *weather_label(int code)
{
    if (code == 0) return "Klart";
    if (code < 4) return "Moln";
    if (code < 50) return "Dimma";
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return "Snö";
    if (code >= 95) return "Åska";
    return "Regn";
}

static void result(const char *text)
{
    xSemaphoreTake(weather_lock, portMAX_DELAY);
    snprintf(forecast, sizeof(forecast), "%s", text);
    xSemaphoreGive(weather_lock);
}

static bool request(unsigned city, char *data)
{
    char url[310];
    snprintf(url, sizeof(url),
        "https://api.open-meteo.com/v1/forecast?%s&current=temperature_2m,weather_code"
        "&daily=temperature_2m_max,temperature_2m_min,weather_code&timezone=Europe%%2FStockholm&forecast_days=3",
        cities[city].coordinates);
    const esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 7000, .disable_auto_redirect = true, .buffer_size = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK &&
        esp_http_client_fetch_headers(client) >= 0 &&
        esp_http_client_get_status_code(client) == 200) {
        int count = esp_http_client_read_response(client, data, RESPONSE_MAX - 1);
        if (count > 0 && count < RESPONSE_MAX - 1 &&
            esp_http_client_is_complete_data_received(client)) {
            data[count] = 0;
            ok = true;
        }
    }
    esp_http_client_cleanup(client);
    return ok;
}

static bool format_weather(unsigned city, char *data, char *text, size_t size)
{
    cJSON *root = cJSON_Parse(data);
    const cJSON *now = cJSON_GetObjectItemCaseSensitive(root, "current");
    const cJSON *daily = cJSON_GetObjectItemCaseSensitive(root, "daily");
    const cJSON *temp = cJSON_GetObjectItemCaseSensitive(now, "temperature_2m");
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(now, "weather_code");
    const cJSON *highs = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_max");
    const cJSON *lows = cJSON_GetObjectItemCaseSensitive(daily, "temperature_2m_min");
    const cJSON *codes = cJSON_GetObjectItemCaseSensitive(daily, "weather_code");
    bool valid = cJSON_IsNumber(temp) && cJSON_IsNumber(code);
    if (valid) {
        snprintf(text, size, "%s  %.0f°C  %s", cities[city].name,
                 temp->valuedouble, weather_label(code->valueint));
        static const char *days[] = {"I dag", "I morgon", "Dag 3"};
        for (int i = 0; i < 3; ++i) {
            const cJSON *high = cJSON_GetArrayItem(highs, i);
            const cJSON *low = cJSON_GetArrayItem(lows, i);
            const cJSON *day_code = cJSON_GetArrayItem(codes, i);
            if (!cJSON_IsNumber(high) || !cJSON_IsNumber(low) || !cJSON_IsNumber(day_code)) {
                valid = false;
                break;
            }
            size_t used = strlen(text);
            snprintf(text + used, size - used, "\n%s: %.0f / %.0f°C  %s",
                     days[i], low->valuedouble, high->valuedouble, weather_label(day_code->valueint));
        }
    }
    cJSON_Delete(root);
    return valid;
}

static void weather_loop(void *arg)
{
    static char data[RESPONSE_MAX];
    for (;;) {
        uint32_t city;
        if (xTaskNotifyWait(0, UINT32_MAX, &city, portMAX_DELAY) != pdTRUE) continue;
        char text[sizeof(forecast)];
        if (request(city, data) && format_weather(city, data, text, sizeof(text))) {
            ESP_LOGI("nova_weather", "Forecast received for %s", cities[city].name);
            result(text);
        } else {
            ESP_LOGW("nova_weather", "Forecast request failed");
            result("Vädret kunde inte hämtas.");
        }
    }
}

void nova_services_init(void)
{
    nvs_flash_init();
    weather_lock = xSemaphoreCreateMutex();
}

const char *nova_weather_city(unsigned city)
{
    return cities[city % (sizeof(cities) / sizeof(cities[0]))].name;
}

void nova_weather_request(unsigned city)
{
    if (!weather_lock) return;
    if (!weather_task &&
        xTaskCreate(weather_loop, "nova_weather", 6144, NULL, 3, &weather_task) != pdPASS) {
        result("För lite ledigt minne.");
        return;
    }
    result("Hämtar prognos...");
    xTaskNotify(weather_task, city % (sizeof(cities) / sizeof(cities[0])), eSetValueWithOverwrite);
}

void nova_weather_status(char *text, size_t size)
{
    if (!weather_lock) {
        snprintf(text, size, "Vädret är ej tillgängligt.");
        return;
    }
    xSemaphoreTake(weather_lock, portMAX_DELAY);
    snprintf(text, size, "%s", forecast);
    xSemaphoreGive(weather_lock);
}

bool nova_note_load(bool calendar, char *text, size_t size)
{
    if (!size) return false;
    text[0] = 0;
    nvs_handle_t handle;
    esp_err_t err = nvs_open("nova_user", NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return true;
    if (err != ESP_OK) return false;
    err = nvs_get_str(handle, calendar ? "agenda" : "memory", text, &size);
    nvs_close(handle);
    return err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND;
}

bool nova_note_save(bool calendar, const char *text)
{
    nvs_handle_t handle;
    if (nvs_open("nova_user", NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_str(handle, calendar ? "agenda" : "memory", text);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err == ESP_OK;
}
