#include "gemini.h"
#include "audio.h"
#include "network.h"

#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "driver/usb_serial_jtag.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"

enum { NO_TOKEN, READY, CONNECTING, LISTENING, WAITING, SPEAKING, DONE, FAILED };
enum { TOKEN_MAX = 1024, MESSAGE_MAX = 24576, PCM_FRAME = 320 };
static const char uri[] = "wss://generativelanguage.googleapis.com/ws/"
                          "google.ai.generativelanguage.v1beta.GenerativeService."
                          "BidiGenerateContentConstrained";
static int session_local_seconds;
typedef enum { LIVE_QUESTION, WEB_QUESTION, TEST_VOICE, TEST_SEARCH, TEST_COMMAND } session_kind_t;
static session_kind_t session_kind;
static bool start_session(int local_seconds, session_kind_t kind);
static atomic_int failure_stage;
static atomic_uint close_code, response_bytes, sent_bytes;
static atomic_bool search_used, quota_error;
static atomic_bool capture_while_connecting;
static atomic_uint buffered_bytes, dropped_bytes;
enum { CONNECT_FAILED, SETUP_FAILED, SEND_FAILED, NO_RESPONSE, NO_AUDIO };
static atomic_int state;
static atomic_bool connected, setup_complete, received_turn, closed, protocol_error, stop_requested;
static atomic_bool session_active, finish_requested;
static bool waiting_for_token;
static char token[TOKEN_MAX];
static int64_t token_expires;
typedef struct { char url[240]; char secret[65]; } broker_config_t;
static broker_config_t broker_config;
static atomic_bool broker_enabled;
static bool fetch_broker_token(const broker_config_t *config, char *session_auth);
static char search_query[384];
static atomic_bool search_requested;
static TaskHandle_t broker_task;
static SemaphoreHandle_t token_lock;
static TaskHandle_t session_task;
static StreamBufferHandle_t input_pcm, output_pcm;
static char *message;
static size_t message_used;
static int16_t resample_tail[3];
static unsigned resample_count;

static void decode_audio(const char *data)
{
    size_t remaining = strlen(data);
    while (remaining && !stop_requested && !protocol_error) {
        size_t length = remaining > 1024 ? 1024 : remaining;
        uint8_t bytes[768];
        size_t count = 0;
        int decoded = mbedtls_base64_decode(bytes, sizeof(bytes), &count,
                                            (const unsigned char *)data, length);
        if (decoded != 0 || count % 2) {
            ESP_LOGW("nova_gemini", "Invalid audio chunk: base64=%d, bytes=%u",
                     decoded, (unsigned)count);
            protocol_error = true;
            return;
        }
        int16_t pcm[512];
        size_t written = 0;
        for (size_t i = 0; i < count; i += 2) {
            resample_tail[resample_count++] = (int16_t)(bytes[i] | bytes[i + 1] << 8);
            if (resample_count == 3) {
                pcm[written++] = (resample_tail[0] + resample_tail[1]) / 2;
                pcm[written++] = (resample_tail[1] + resample_tail[2]) / 2;
                resample_count = 0;
            }
        }
        const uint8_t *start = (const uint8_t *)pcm;
        size_t size = written * sizeof(int16_t);
        while (size && !stop_requested) {
            size_t sent = xStreamBufferSend(output_pcm, start, size, pdMS_TO_TICKS(1600));
            if (!sent) {
                ESP_LOGW("nova_gemini", "Speaker queue stopped draining");
                protocol_error = true;
                return;
            }
            response_bytes += sent;
            start += sent;
            size -= sent;
        }
        data += length;
        remaining -= length;
    }
}

static void handle_message(void)
{
    message[message_used] = 0;
    cJSON *root = cJSON_Parse(message);
    if (!root) {
        ESP_LOGW("nova_gemini", "Invalid JSON response: bytes=%u, largest heap block=%u",
                 (unsigned)message_used, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
        protocol_error = true;
        return;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "setupComplete")) {
        setup_complete = true;
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "error")) {
        ESP_LOGW("nova_gemini", "Live server returned an error");
        protocol_error = true;
    }
    if ((session_kind == LIVE_QUESTION || session_kind == TEST_COMMAND) && !search_requested) {
        const cJSON *calls = cJSON_GetObjectItemCaseSensitive(
            cJSON_GetObjectItemCaseSensitive(root, "toolCall"), "functionCalls");
        const cJSON *call;
        cJSON_ArrayForEach(call, calls) {
            const char *name = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(call, "name"));
            const char *query = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(
                cJSON_GetObjectItemCaseSensitive(call, "args"), "query"));
            if (name && !strcmp(name, "nova_web_search") && query && *query &&
                strlen(query) < sizeof(search_query)) {
                strcpy(search_query, query);
                search_requested = true;
                break;
            }
        }
    }
    const cJSON *content = cJSON_GetObjectItemCaseSensitive(root, "serverContent");
    const cJSON *grounding = cJSON_GetObjectItemCaseSensitive(content, "groundingMetadata");
    if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(grounding, "webSearchQueries")) > 0 ||
        cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(grounding, "groundingChunks")) > 0) {
        if (!atomic_exchange(&search_used, true)) ESP_LOGI("nova_gemini", "Google Search grounding received");
    }
    const cJSON *turn = cJSON_GetObjectItemCaseSensitive(content, "modelTurn");
    const cJSON *parts = cJSON_GetObjectItemCaseSensitive(turn, "parts");
    const cJSON *part;
    cJSON_ArrayForEach(part, parts) {
        const cJSON *blob = cJSON_GetObjectItemCaseSensitive(part, "inlineData");
        const char *type = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(blob, "mimeType"));
        const char *data = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(blob, "data"));
        if (!search_requested && type && data && *data && !strncmp(type, "audio/pcm", 9)) {
            state = SPEAKING;
            nova_audio_notify();
            decode_audio(data);
        }
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(content, "turnComplete"))) {
        received_turn = true;
    }
    cJSON_Delete(root);
}

// Keep the JSON envelope but stream large inline PCM strings to the speaker.
static char encoded_audio[1025];
static size_t encoded_used, scanned_until;
static bool streaming_audio;

static void append_live_payload(const char *data, size_t length)
{
    while (length && !protocol_error && !stop_requested && !search_requested) {
        if (streaming_audio) {
            const char *end = memchr(data, '"', length);
            size_t count = end ? (size_t)(end - data) : length;
            size_t room = sizeof(encoded_audio) - 1 - encoded_used;
            if (count > room) count = room;
            memcpy(encoded_audio + encoded_used, data, count);
            encoded_used += count;
            data += count;
            length -= count;
            if (encoded_used == sizeof(encoded_audio) - 1 || (end && data == end)) {
                encoded_audio[encoded_used] = 0;
                decode_audio(encoded_audio);
                encoded_used = 0;
            }
            if (end && data == end) {
                streaming_audio = false;
                scanned_until = message_used;
            }
            continue;
        }

        size_t room = MESSAGE_MAX - 1 - message_used;
        size_t count = length < room ? length : room;
        memcpy(message + message_used, data, count);
        message[message_used + count] = 0;
        char *blob = strstr(message + scanned_until, "\"inlineData\"");
        char *key = blob ? strstr(blob, "\"data\"") : NULL;
        char *value = key ? key + sizeof("\"data\"") - 1 : NULL;
        if (value) {
            while (isspace((unsigned char)*value)) ++value;
            if (*value == ':') {
                ++value;
                while (isspace((unsigned char)*value)) ++value;
            }
        }
        if (value && *value == '"' && value + 1 >= message + message_used) {
            size_t prefix = (size_t)(value + 1 - message);
            size_t consumed = prefix - message_used;
            message_used = prefix;
            data += consumed;
            length -= consumed;
            streaming_audio = true;
            state = SPEAKING;
            nova_audio_notify();
        } else {
            message_used += count;
            data += count;
            length -= count;
            if (!count) {
                ESP_LOGW("nova_gemini", "Live envelope exceeded receive buffer");
                protocol_error = true;
            }
        }
    }
}

static void websocket_event(void *arg, esp_event_base_t base, int32_t event, void *event_data)
{
    const esp_websocket_event_data_t *data = event_data;
    if (event == WEBSOCKET_EVENT_CONNECTED) {
        connected = true;
    } else if (event == WEBSOCKET_EVENT_DISCONNECTED || event == WEBSOCKET_EVENT_ERROR) {
        closed = true;
    } else if (event == WEBSOCKET_EVENT_DATA) {
        if (data->op_code == 8) {
            if (data->payload_offset == 0 && data->data_len >= 2) {
                const uint8_t *payload = (const uint8_t *)data->data_ptr;
                close_code = (payload[0] << 8) | payload[1];
                char reason[125];
                size_t length = (size_t)data->data_len - 2;
                if (length >= sizeof(reason)) length = sizeof(reason) - 1;
                memcpy(reason, payload + 2, length);
                reason[length] = 0;
                if (strstr(reason, "quota") || strstr(reason, "RESOURCE_EXHAUSTED")) {
                    quota_error = true;
                }
            }
            closed = true;
        }
        if (data->op_code != 0 && data->op_code != 1 && data->op_code != 2) return;
        if (!data->payload_offset && data->op_code) {
            message_used = encoded_used = scanned_until = 0;
            streaming_audio = false;
        }
        if (data->data_len > 0) append_live_payload(data->data_ptr, (size_t)data->data_len);
        if (data->fin && data->payload_offset + data->data_len == data->payload_len &&
            !protocol_error && !stop_requested && !search_requested) {
            if (streaming_audio) {
                protocol_error = true;
            } else {
                handle_message();
            }
            message_used = 0;
        }
    }
}

static bool send_text(esp_websocket_client_handle_t ws, const char *text)
{
    int length = strlen(text);
    return esp_websocket_client_send_text(ws, text, length, pdMS_TO_TICKS(2200)) == length;
}

static bool send_pcm(esp_websocket_client_handle_t ws, const int16_t *pcm, size_t bytes)
{
    static char json[1820];
    const char prefix[] = "{\"realtimeInput\":{\"audio\":{\"mimeType\":\"audio/pcm;rate=16000\",\"data\":\"";
    size_t position = sizeof(prefix) - 1;
    size_t count = 0;
    memcpy(json, prefix, position);
    if (mbedtls_base64_encode((unsigned char *)json + position, sizeof(json) - position - 5,
                             &count, (const unsigned char *)pcm, bytes) != 0) return false;
    memcpy(json + position + count, "\"}}}", 5);
    if (!send_text(ws, json)) return false;
    sent_bytes += bytes;
    return true;
}

static bool valid_session(void)
{
    return !closed && !protocol_error && !stop_requested && !search_requested;
}

static bool converse(esp_websocket_client_handle_t ws)
{
    int64_t deadline = esp_timer_get_time() + 12000000;
    while (!connected && valid_session() && esp_timer_get_time() < deadline) vTaskDelay(pdMS_TO_TICKS(25));
    if (!connected || !valid_session()) return false;
    failure_stage = SETUP_FAILED;
    char time_context[180];
    if (session_local_seconds >= 0) {
        snprintf(time_context, sizeof(time_context),
                 " NOVAs lokala klocka visade %02d:%02d vid samtalets start. "
                 "Använd den tiden när användaren frågar vad klockan är.",
                 session_local_seconds / 3600, session_local_seconds / 60 % 60);
    } else {
        strcpy(time_context, " NOVAs lokala klocka har ännu ingen giltig tid.");
    }
    bool search = session_kind == WEB_QUESTION || session_kind == TEST_SEARCH;
    const char *tools = search ? "\"tools\":[{\"googleSearch\":{}}]," : "";
    const char *search_context = search ?
        " Använd Google Sök. Översätt informationen i källorna till svenska innan du svarar." : "";
    if ((session_kind == LIVE_QUESTION || session_kind == TEST_COMMAND) && broker_enabled) {
        tools = "\"tools\":[{\"functionDeclarations\":[{\"name\":\"nova_web_search\","
                "\"description\":\"Sök på Google när användaren uttryckligen ber om det.\","
                "\"parameters\":{\"type\":\"OBJECT\",\"properties\":{\"query\":{\"type\":\"STRING\"}},"
                "\"required\":[\"query\"]}}]}],";
        search_context = " Om användaren säger googla eller sök på nätet, anropa nova_web_search "
                         "med sökfrågan formulerad på svenska. I övrigt svarar du direkt.";
    }
    char setup[1024];
    snprintf(setup, sizeof(setup),
        "{\"setup\":{\"model\":\"models/gemini-4-live\","
        "\"generationConfig\":{\"responseModalities\":[\"AUDIO\"]},"
        "%s\"systemInstruction\":{\"parts\":[{\"text\":\"Svara alltid på svenska (sv-SE), även om frågan eller sökresultaten är på engelska. Ge korta svar.%s%s\"}]}}}",
        tools, search_context, time_context);
    if (!send_text(ws, setup)) return false;
    deadline = esp_timer_get_time() + 8000000;
    while (!setup_complete && valid_session() && esp_timer_get_time() < deadline) vTaskDelay(pdMS_TO_TICKS(25));
    if (!setup_complete || !valid_session()) return false;
    failure_stage = SEND_FAILED;
    if (session_kind == WEB_QUESTION && search_query[0]) {
        state = WAITING;
        cJSON *request = cJSON_CreateObject();
        cJSON *input = cJSON_AddObjectToObject(request, "realtimeInput");
        char *payload = cJSON_AddStringToObject(input, "text", search_query) ?
                        cJSON_PrintUnformatted(request) : NULL;
        bool sent = payload && send_text(ws, payload);
        cJSON_free(payload);
        cJSON_Delete(request);
        if (!sent) return false;
    } else if (session_kind == TEST_VOICE || session_kind == TEST_SEARCH || session_kind == TEST_COMMAND) {
        state = WAITING;
        const char *test_question = session_kind == TEST_SEARCH ?
            "{\"realtimeInput\":{\"text\":\"Använd Google Sök för att slå upp vem som fick Nobelpriset i fysik 2025. Svara kort på svenska.\"}}" :
            session_kind == TEST_COMMAND ?
            "{\"realtimeInput\":{\"text\":\"Googla vem som fick Nobelpriset i fysik 2025.\"}}" :
            "{\"realtimeInput\":{\"text\":\"Räkna högt på svenska från ett till etthundra i lugn takt. Hoppa inte över något tal.\"}}";
        if (!send_text(ws, test_question)) return false;
    } else {
        state = LISTENING;
        nova_audio_notify();
        int16_t pcm[PCM_FRAME * 2];
        deadline = esp_timer_get_time() + 25000000;
        while (state == LISTENING && !finish_requested && valid_session() &&
               esp_timer_get_time() < deadline) {
            size_t count = xStreamBufferReceive(input_pcm, pcm, sizeof(pcm), pdMS_TO_TICKS(90));
            if (count && !send_pcm(ws, pcm, count)) return false;
        }
        int listening = LISTENING;
        if (valid_session() && atomic_compare_exchange_strong(&state, &listening, WAITING)) {
            size_t count;
            while ((count = xStreamBufferReceive(input_pcm, pcm, sizeof(pcm), 0)) > 0) {
                if (!send_pcm(ws, pcm, count)) return false;
            }
            if (!send_text(ws, "{\"realtimeInput\":{\"audioStreamEnd\":true}}")) return false;
        }
    }
    failure_stage = NO_RESPONSE;
    deadline = esp_timer_get_time() + 40000000;
    unsigned last_received = 0;
    while (!received_turn && valid_session()) {
        int64_t now = esp_timer_get_time();
        unsigned received = response_bytes;
        if (received != last_received) {
            last_received = received;
            deadline = now + 15000000;
        }
        if (now >= deadline) break;
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    if (search_requested || stop_requested || state != SPEAKING) return false;

    bool complete = received_turn && !protocol_error;
    // Play audio already received even if the server disconnected mid-turn.
    failure_stage = NO_AUDIO;
    deadline = esp_timer_get_time() + 5000000;
    while (xStreamBufferBytesAvailable(output_pcm) && esp_timer_get_time() < deadline &&
           !stop_requested) vTaskDelay(pdMS_TO_TICKS(25));
    return complete && response_bytes && !stop_requested &&
           !xStreamBufferBytesAvailable(output_pcm);
}

static bool take_session_token(char *auth, size_t capacity)
{
    int64_t deadline = esp_timer_get_time() + 12000000;
    do {
        xSemaphoreTake(token_lock, portMAX_DELAY);
        bool ready = token[0] && esp_timer_get_time() < token_expires;
        if (ready) {
            snprintf(auth, capacity, "Authorization: Token %s\r\n", token);
            memset(token, 0, sizeof(token));
            waiting_for_token = false;
        }
        xSemaphoreGive(token_lock);
        if (ready) return true;
        vTaskDelay(pdMS_TO_TICKS(40));
    } while (!stop_requested && esp_timer_get_time() < deadline);
    return false;
}

static void session_loop(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        char auth[TOKEN_MAX + 32] = {0};
        bool have_auth = take_session_token(auth, sizeof(auth));
        search_query[0] = 0;
        search_requested = false;
        bool ok;
        do {
            esp_websocket_client_handle_t ws = NULL;
            ok = false;
            failure_stage = CONNECT_FAILED;
            close_code = response_bytes = sent_bytes = 0;
            search_used = false;
            message = have_auth ? malloc(MESSAGE_MAX) : NULL;
            xStreamBufferReset(output_pcm);
            message_used = 0;
            resample_count = 0;
            connected = setup_complete = received_turn = closed = protocol_error = false;
            if (message) {
                const esp_websocket_client_config_t config = {
                    .uri = uri, .headers = auth, .crt_bundle_attach = esp_crt_bundle_attach,
                    .disable_auto_reconnect = true, .network_timeout_ms = 7000,
                    .buffer_size = 2048, .task_stack = 11264,
                };
                ws = esp_websocket_client_init(&config);
                if (ws && esp_websocket_register_events(ws, WEBSOCKET_EVENT_ANY, websocket_event, NULL) == ESP_OK &&
                    esp_websocket_client_start(ws) == ESP_OK) {
                    ok = converse(ws);
                }
            }
            if (!search_requested) stop_requested = true;
            if (ws) esp_websocket_client_destroy(ws);
            memset(auth, 0, sizeof(auth));
            free(message);
            if (!search_requested || stop_requested) break;
            search_requested = false;
            state = WAITING;
            ESP_LOGI("nova_gemini", "Voice requested Google Search");
            broker_config_t config;
            xSemaphoreTake(token_lock, portMAX_DELAY);
            config = broker_config;
            xSemaphoreGive(token_lock);
            if (!fetch_broker_token(&config, auth) || stop_requested) break;
            session_kind = WEB_QUESTION;
        } while (true);
        memset(auth, 0, sizeof(auth));
        stop_requested = true;
        xSemaphoreTake(token_lock, portMAX_DELAY);
        state = token[0] && esp_timer_get_time() < token_expires ? READY : (ok ? DONE : FAILED);
        waiting_for_token = false;
        session_active = false;
        xSemaphoreGive(token_lock);
        if (broker_task) xTaskNotifyGive(broker_task);
        ESP_LOGI("nova_gemini", "%s, stage=%d, setup=%d, turn=%d, sent=%u, received=%u, close=%u, search=%d, quota=%d, early_audio=%u, dropped_audio=%u",
                 ok ? "Turn complete" : "Session ended", (int)failure_stage, (int)setup_complete,
                 (int)received_turn, (unsigned)sent_bytes, (unsigned)response_bytes,
                 (unsigned)close_code, (int)search_used, (int)quota_error,
                 (unsigned)buffered_bytes, (unsigned)dropped_bytes);
    }
}

static bool valid_token(const char *text, size_t length)
{
    if (length < 16 || length >= TOKEN_MAX) return false;
    for (size_t i = 0; i < length; ++i) {
        if (!isalnum((unsigned char)text[i]) && !strchr("-_.~/+=:", text[i])) return false;
    }
    return true;
}

static bool store_token(const char *text, unsigned seconds)
{
    size_t length = strlen(text);
    if (!valid_token(text, length)) return false;
    xSemaphoreTake(token_lock, portMAX_DELAY);
    bool stored = !session_active || waiting_for_token;
    if (stored) {
        memcpy(token, text, length + 1);
        token_expires = esp_timer_get_time() + ((int64_t)seconds * 1000000);
        if (!session_active) state = READY;
    }
    xSemaphoreGive(token_lock);
    return stored;
}

static bool valid_broker(const broker_config_t *config)
{
    size_t length = strnlen(config->url, sizeof(config->url));
    if (length <= 14 || length >= sizeof(config->url) ||
        strncmp(config->url, "https://", 8) || strcmp(config->url + length - 6, "/token")) return false;
    for (const char *p = config->url + 8; p < config->url + length - 6; ++p) {
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '.') return false;
    }
    return strnlen(config->secret, sizeof(config->secret)) == 64 &&
           strspn(config->secret, "0123456789abcdef") == 64;
}

static bool save_broker(const char *line, const char *storage)
{
    broker_config_t next = {0};
    const char *separator = strchr(line, ' ');
    if (!separator || (size_t)(separator - line) >= sizeof(next.url) ||
        strlen(separator + 1) != 64) return false;
    memcpy(next.url, line, separator - line);
    memcpy(next.secret, separator + 1, sizeof(next.secret));
    if (!valid_broker(&next)) return false;
    nvs_handle_t handle;
    if (nvs_open(storage, NVS_READWRITE, &handle) != ESP_OK) return false;
    esp_err_t err = nvs_set_blob(handle, "gemini_broker", &next, sizeof(next));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err != ESP_OK) return false;
    xSemaphoreTake(token_lock, portMAX_DELAY);
    broker_config = next;
    broker_enabled = true;
    if (!session_active) {
        token_expires = 0;
        state = NO_TOKEN;
    }
    xSemaphoreGive(token_lock);
    if (broker_task) xTaskNotifyGive(broker_task);
    return true;
}

static bool fetch_broker_token(const broker_config_t *config, char *session_auth)
{
    const esp_http_client_config_t http = {
        .url = config->url, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .method = HTTP_METHOD_POST, .timeout_ms = 9000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&http);
    if (!client) return false;
    char authorization[72];
    snprintf(authorization, sizeof(authorization), "Bearer %s", config->secret);
    esp_http_client_set_header(client, "Authorization", authorization);
    bool ok = false;
    if (esp_http_client_open(client, 0) == ESP_OK &&
        esp_http_client_fetch_headers(client) >= 0 &&
        esp_http_client_get_status_code(client) == 200) {
        char data[TOKEN_MAX + 64];
        int length = esp_http_client_read_response(client, data, sizeof(data) - 1);
        if (length > 0 && length < sizeof(data) - 1 && esp_http_client_is_complete_data_received(client)) {
            data[length] = 0;
            cJSON *root = cJSON_Parse(data);
            const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, "token");
            const cJSON *lifetime = cJSON_GetObjectItemCaseSensitive(root, "validFor");
            if (cJSON_IsString(value) && cJSON_IsNumber(lifetime) &&
                lifetime->valueint >= 30 && lifetime->valueint <= 270) {
                if (session_auth) {
                    ok = valid_token(value->valuestring, strlen(value->valuestring));
                    if (ok) snprintf(session_auth, TOKEN_MAX + 32, "Authorization: Token %s\r\n",
                                     value->valuestring);
                } else {
                    ok = store_token(value->valuestring, lifetime->valueint);
                }
            }
            cJSON_Delete(root);
        }
    }
    esp_http_client_cleanup(client);
    return ok;
}

static void broker_loop(void *arg)
{
    for (;;) {
        if (!broker_enabled || !nova_network_online()) {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
            continue;
        }
        broker_config_t config;
        xSemaphoreTake(token_lock, portMAX_DELAY);
        int64_t remaining = token_expires - esp_timer_get_time();
        bool fetch = waiting_for_token ||
                     (!session_active && (!token[0] || remaining <= 20000000));
        config = broker_config;
        xSemaphoreGive(token_lock);
        if (fetch) {
            bool ok = fetch_broker_token(&config, NULL);
            ESP_LOGI("nova_gemini", "%s", ok ? "Cloud token ready" : "Cloud token unavailable");
            if (!ok) {
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(20000));
                continue;
            }
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2000));
    }
}

static void token_line(const char *line)
{
    if (!strcmp(line, "NOVA_LIVE_PROBE")) {
        ESP_LOGI("nova_gemini", "USB provisioning ready");
        return;
    }
    if (!strcmp(line, "NOVA_LIVE_STATUS")) {
        ESP_LOGI("nova_gemini", "state=%d stage=%d setup=%d turn=%d sent=%u received=%u close=%u",
                 (int)state, (int)failure_stage, (int)setup_complete, (int)received_turn,
                 (unsigned)sent_bytes, (unsigned)response_bytes, (unsigned)close_code);
        return;
    }
    if (!strcmp(line, "NOVA_LIVE_TEST_COMMAND")) {
        bool started = start_session(-1, TEST_COMMAND);
        ESP_LOGI("nova_gemini", "Synthetic voice command test: %s", started ? "started" : "not ready");
        return;
    }
    if (!strcmp(line, "NOVA_LIVE_TEST") || !strcmp(line, "NOVA_LIVE_TEST_SEARCH")) {
        bool started = start_session(-1, !strcmp(line, "NOVA_LIVE_TEST_SEARCH") ? TEST_SEARCH : TEST_VOICE);
        ESP_LOGI("nova_gemini", "Synthetic text test: %s", started ? "started" : "not ready");
        return;
    }
    const char cloud_prefix[] = "NOVA_CLOUD ";
    if (!strncmp(line, cloud_prefix, sizeof(cloud_prefix) - 1)) {
        ESP_LOGI("nova_gemini", "%s", save_broker(line + sizeof(cloud_prefix) - 1, "nova_user") ?
                 "Cloud configuration saved" : "Cloud configuration rejected");
        return;
    }
    const char prefix[] = "NOVA_LIVE_TOKEN ";
    if (!strncmp(line, prefix, sizeof(prefix) - 1) && store_token(line + sizeof(prefix) - 1, 260)) {
        ESP_LOGI("nova_gemini", "Temporary credential received");
    }
}

static void usb_loop(void *arg)
{
    char line[TOKEN_MAX + 20];
    size_t used = 0;
    bool overflow = false;
    while (true) {
        unsigned char byte;
        if (usb_serial_jtag_read_bytes(&byte, 1, pdMS_TO_TICKS(500)) != 1) continue;
        if (byte == '\r' || byte == '\n') {
            if (!overflow && used) {
                line[used] = 0;
                token_line(line);
                memset(line, 0, used);
            }
            used = 0;
            overflow = false;
        } else if (byte < 32 || byte > 126 || used + 1 >= sizeof(line)) {
            overflow = true;
        } else if (!overflow) {
            line[used++] = byte;
        }
    }
}

void nova_gemini_init(void)
{
    usb_serial_jtag_driver_config_t usb = { .tx_buffer_size = 512, .rx_buffer_size = 1536 };
    if (!usb_serial_jtag_is_driver_installed() && usb_serial_jtag_driver_install(&usb) != ESP_OK) return;
    token_lock = xSemaphoreCreateMutex();
    input_pcm = xStreamBufferCreate(16000, PCM_FRAME * sizeof(int16_t));
    output_pcm = xStreamBufferCreate(24000, PCM_FRAME * sizeof(int16_t));
    if (!token_lock || !input_pcm || !output_pcm) return;
    ESP_LOGI("nova_gemini", "Boot reset reason=%d", (int)esp_reset_reason());
    if (xTaskCreate(session_loop, "nova_gemini", 10240, NULL, 3, &session_task) != pdPASS) return;
    const char *const storage[] = {"nova_user"};
    for (size_t i = 0; i < sizeof(storage) / sizeof(storage[0]) && !broker_enabled; ++i) {
        nvs_handle_t handle;
        if (nvs_open(storage[i], NVS_READONLY, &handle) == ESP_OK) {
            size_t size = sizeof(broker_config);
            if (nvs_get_blob(handle, "gemini_broker", &broker_config, &size) == ESP_OK &&
                size == sizeof(broker_config) && valid_broker(&broker_config)) broker_enabled = true;
            nvs_close(handle);
        }
    }
    xTaskCreate(broker_loop, "nova_token", 6144, NULL, 3, &broker_task);
    xTaskCreate(usb_loop, "nova_usb", 3072, NULL, 3, NULL);
}

static bool start_session(int local_seconds, session_kind_t kind)
{
    if (!session_task || !nova_network_online()) return false;
    xSemaphoreTake(token_lock, portMAX_DELAY);
    bool ready = token[0] && esp_timer_get_time() < token_expires;
    bool ok = !session_active && (ready || (broker_enabled && broker_task));
    if (ok) {
        stop_requested = false;
        finish_requested = false;
        quota_error = false;
        session_active = true;
        waiting_for_token = !ready;
        session_local_seconds = local_seconds;
        session_kind = kind;
        xStreamBufferReset(input_pcm);
        buffered_bytes = dropped_bytes = 0;
        capture_while_connecting = kind == LIVE_QUESTION || kind == WEB_QUESTION;
        state = CONNECTING;
        if (waiting_for_token) {
            ESP_LOGI("nova_gemini", "Voice start queued for cloud token");
            xTaskNotifyGive(broker_task);
        }
        xTaskNotifyGive(session_task);
        if (capture_while_connecting) nova_audio_notify();
    }
    xSemaphoreGive(token_lock);
    return ok;
}

bool nova_gemini_start(int local_seconds)
{
    return start_session(local_seconds, LIVE_QUESTION);
}

bool nova_gemini_start_search(int local_seconds)
{
    return start_session(local_seconds, WEB_QUESTION);
}

bool nova_gemini_quota_error(void)
{
    return quota_error;
}

void nova_gemini_finish_question(void)
{
    if (state == LISTENING) finish_requested = true;
}

void nova_gemini_stop(void)
{
    stop_requested = true;
}

const char *nova_gemini_status(void)
{
    switch (state) {
    case READY: return nova_network_online() ? "Redo. Säg Hej Nova." : "Väntar på Wi-Fi.";
    case CONNECTING: return "Ansluter till Gemini…";
    case LISTENING: return "Lyssnar. Tryck Klar när du talat färdigt.";
    case WAITING: return "Väntar på svar";
    case SPEAKING: return "Gemini svarar";
    case DONE: return broker_enabled ? "Klart. Hämtar nästa token." : "Klart. Nytt token via USB.";
    case FAILED:
        if (quota_error) return "Google: kvoten är slut.";
        switch (failure_stage) {
        case CONNECT_FAILED: return "Gemini kunde inte ansluta.";
        case SETUP_FAILED: return "Gemini startade inte sessionen.";
        case SEND_FAILED: return "Ljudet kunde inte skickas.";
        case NO_RESPONSE: return "Inget svar från Gemini.";
        case NO_AUDIO: return "Svaret gav inget spelbart ljud.";
        }
        return "Gemini-sessionen avbröts.";
    default: return broker_enabled ? "Hämtar token från molnet." : "Gemini behöver token via USB.";
    }
}

nova_voice_phase_t nova_gemini_phase(void)
{
    switch (state) {
    case CONNECTING: return NOVA_VOICE_CONNECTING;
    case LISTENING: return NOVA_VOICE_LISTENING;
    case WAITING: return NOVA_VOICE_WAITING;
    case SPEAKING: return NOVA_VOICE_SPEAKING;
    default: return NOVA_VOICE_IDLE;
    }
}

bool nova_gemini_listening(void)
{
    int phase = state;
    return !stop_requested && (phase == LISTENING || (phase == CONNECTING && capture_while_connecting));
}

bool nova_gemini_speaking(void)
{
    return state == SPEAKING && !stop_requested;
}

void nova_gemini_record(const int16_t *samples, size_t count)
{
    if (!nova_gemini_listening()) return;
    bool connecting = state == CONNECTING;
    size_t bytes = count * sizeof(*samples);
    size_t written = xStreamBufferSend(input_pcm, samples, bytes, 0);
    if (connecting) buffered_bytes += written;
    dropped_bytes += bytes - written;
}

size_t nova_gemini_play(int16_t *samples, size_t capacity)
{
    return output_pcm && nova_gemini_speaking() ?
        xStreamBufferReceive(output_pcm, samples, capacity * sizeof(*samples), pdMS_TO_TICKS(30)) : 0;
}
