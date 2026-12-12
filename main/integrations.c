#include "integrations.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static char google_ical[512];
static char ha_url[180], ha_entity[80], ha_token[512];
static char agenda[400] = "Ange Googles privata iCal-adress.";
static char home_status[92] = "Ange HTTPS-adress, enhet och token.";
static TaskHandle_t worker;
static SemaphoreHandle_t lock;
static bool pending;

static bool safe_url(const char *text)
{
    if (strncmp(text, "https://", 8) || !isalnum((unsigned char)text[8])) return false;
    return !strpbrk(text, " \t\r\n#@");
}

static bool set_setting(nova_setting_t setting, const char *text)
{
    if (setting == NOVA_CALENDAR) {
        const char prefix[] = "https://calendar.google.com/calendar/ical/";
        if (!safe_url(text) || strncmp(text, prefix, sizeof(prefix) - 1) ||
            strlen(text) >= sizeof(google_ical)) return false;
        snprintf(google_ical, sizeof(google_ical), "%s", text);
        return true;
    }
    if (setting == NOVA_HOME_URL) {
        if (!safe_url(text) || strlen(text) >= sizeof(ha_url) ||
            strpbrk(text + 8, "/?")) return false;
        snprintf(ha_url, sizeof(ha_url), "%s", text);
        return true;
    }
    if (setting == NOVA_HOME_ENTITY) {
        if (strncmp(text, "switch.", 7) && strncmp(text, "light.", 6)) return false;
        if (strlen(text) >= sizeof(ha_entity) || !strchr(text, '.')[1]) return false;
        for (const char *p = text; *p; ++p) {
            if (!isalnum((unsigned char)*p) && *p != '_' && *p != '.') return false;
        }
        snprintf(ha_entity, sizeof(ha_entity), "%s", text);
        return true;
    }
    if (!text[0] || strlen(text) >= sizeof(ha_token) || strpbrk(text, " \r\n\t")) return false;
    snprintf(ha_token, sizeof(ha_token), "%s", text);
    return true;
}

bool nova_integration_set(nova_setting_t setting, const char *text)
{
    if (!lock) return set_setting(setting, text);
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = !pending && set_setting(setting, text);
    xSemaphoreGive(lock);
    return ok;
}

static esp_http_client_handle_t make_client(const char *url)
{
    const esp_http_client_config_t config = {
        .url = url, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .timeout_ms = 7000,
    };
    return esp_http_client_init(&config);
}

static void switch_device(bool on, char *text, size_t size)
{
    char url[244], authorization[520], body[110];
    snprintf(url, sizeof(url), "%s/api/services/%s/turn_%s", ha_url,
             strncmp(ha_entity, "light.", 6) == 0 ? "light" : "switch", on ? "on" : "off");
    snprintf(authorization, sizeof(authorization), "Bearer %s", ha_token);
    snprintf(body, sizeof(body), "{\"entity_id\":\"%s\"}", ha_entity);
    esp_http_client_handle_t client = make_client(url);
    if (!client) {
        snprintf(text, size, "HTTPS kunde inte startas.");
        return;
    }
    esp_http_client_set_method(client, HTTP_METHOD_POST);
    esp_http_client_set_header(client, "Authorization", authorization);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, body, strlen(body));
    int status = esp_http_client_perform(client) == ESP_OK ? esp_http_client_get_status_code(client) : 0;
    esp_http_client_cleanup(client);
    if (status == 200) snprintf(text, size, "Home Assistant: %s", on ? "på" : "av");
    else if (status) snprintf(text, size, "Home Assistant: HTTP %d", status);
    else snprintf(text, size, "Kunde inte nå Home Assistant.");
}

typedef struct {
    char date[9];
    char title[68];
} calendar_entry_t;

static void calendar_line(char *line, calendar_entry_t *event, calendar_entry_t next[4],
                          const char *today, bool *in_event)
{
    if (!strcmp(line, "BEGIN:VEVENT")) {
        memset(event, 0, sizeof(*event));
        *in_event = true;
    } else if (*in_event && !strncmp(line, "DTSTART", 7) && (line[7] == ':' || line[7] == ';')) {
        const char *value = strchr(line, ':');
        if (value && strlen(value + 1) >= 8) {
            for (unsigned i = 1; i <= 8; ++i) if (!isdigit((unsigned char)value[i])) return;
            memcpy(event->date, value + 1, 8);
        }
    } else if (*in_event && !strncmp(line, "SUMMARY:", 8)) {
        snprintf(event->title, sizeof(event->title), "%.67s", line + 8);
        size_t used = strlen(event->title);
        if (line[8 + used]) {
            while (used && ((unsigned char)line[8 + used] & 0xc0) == 0x80) --used;
            event->title[used] = 0;
        }
    } else if (*in_event && !strcmp(line, "END:VEVENT")) {
        *in_event = false;
        if (!event->date[0] || strcmp(event->date, today) < 0) return;
        for (unsigned i = 0; i < 4; ++i) {
            if (!next[i].date[0] || strcmp(event->date, next[i].date) < 0) {
                for (unsigned j = 3; j > i; --j) next[j] = next[j - 1];
                next[i] = *event;
                break;
            }
        }
    }
}

static void calendar_read(char *text, size_t size)
{
    const time_t now = time(NULL);
    if (now < 1700000000) {
        snprintf(text, size, "Väntar på nätverkstid.");
        return;
    }
    struct tm local;
    char today[9];
    localtime_r(&now, &local);
    strftime(today, sizeof(today), "%Y%m%d", &local);
    esp_http_client_handle_t client = make_client(google_ical);
    if (!client) return;
    calendar_entry_t next[4] = {0}, event = {0};
    bool in_event = false;
    bool ok = false;
    unsigned bytes = 0;
    if (esp_http_client_open(client, 0) == ESP_OK &&
        esp_http_client_fetch_headers(client) >= 0 &&
        esp_http_client_get_status_code(client) == 200) {
        char chunk[512], line[256];
        unsigned used = 0;
        bool drop = false;
        bool valid_calendar = false;
        int got;
        while (bytes < 262144 && (got = esp_http_client_read(client, chunk, sizeof(chunk))) > 0) {
            bytes += got;
            for (int i = 0; i < got; ++i) {
                char c = chunk[i];
                if (c == '\n') {
                    if (!drop) {
                        line[used] = 0;
                        if (!strcmp(line, "BEGIN:VCALENDAR")) valid_calendar = true;
                        calendar_line(line, &event, next, today, &in_event);
                    }
                    used = 0;
                    drop = false;
                } else if (c != '\r') {
                    if (used < sizeof(line) - 1) line[used++] = c;
                    else drop = true;
                }
            }
        }
        ok = valid_calendar && esp_http_client_is_complete_data_received(client);
    }
    esp_http_client_cleanup(client);
    if (!ok) {
        snprintf(text, size, "Kalendern kunde inte läsas.");
    } else if (!next[0].date[0]) {
        snprintf(text, size, "Inga kommande poster i flödet.");
    } else {
        text[0] = 0;
        for (unsigned i = 0; i < 4 && next[i].date[0]; ++i) {
            size_t used = strlen(text);
            snprintf(text + used, size - used, "%s%.2s/%.2s  %s", i ? "\n" : "",
                     next[i].date + 6, next[i].date + 4, next[i].title);
        }
    }
}

static void loop(void *arg)
{
    for (;;) {
        uint32_t command;
        if (xTaskNotifyWait(0, UINT32_MAX, &command, portMAX_DELAY) != pdTRUE) continue;
        char result[400] = "Begäran misslyckades.";
        if (command == 0) calendar_read(result, sizeof(result));
        else switch_device(command == 2, result, sizeof(result));
        xSemaphoreTake(lock, portMAX_DELAY);
        char *target = command ? home_status : agenda;
        size_t size = command ? sizeof(home_status) : sizeof(agenda);
        snprintf(target, size, "%s", result);
        pending = false;
        xSemaphoreGive(lock);
    }
}

void nova_integration_action(bool home, bool on)
{
    if (!lock) lock = xSemaphoreCreateMutex();
    if (!lock) return;
    xSemaphoreTake(lock, portMAX_DELAY);
    if (!pending) {
        char *text = home ? home_status : agenda;
        size_t size = home ? sizeof(home_status) : sizeof(agenda);
        if (home ? (!ha_url[0] || !ha_entity[0] || !ha_token[0]) : !google_ical[0]) {
            snprintf(text, size, "Fyll i inställningarna först.");
        } else if (!worker && xTaskCreate(loop, "nova_links", 7168, NULL, 3, &worker) != pdPASS) {
            snprintf(text, size, "Otillräckligt minne.");
        } else {
            pending = true;
            snprintf(text, size, "Ansluter...");
            xTaskNotify(worker, home ? (on ? 2 : 1) : 0, eSetValueWithOverwrite);
        }
    }
    xSemaphoreGive(lock);
}

void nova_integration_status(bool home, char *text, size_t size)
{
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    snprintf(text, size, "%s", home ? home_status : agenda);
    if (lock) xSemaphoreGive(lock);
}
