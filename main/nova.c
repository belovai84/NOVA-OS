#include "board.h"
#include "audio.h"
#include "network.h"
#include "services.h"
#include "integrations.h"
#include "wake.h"
#include "gemini.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"
#include "esp_wifi.h"
#include "esp_system.h"

#include <inttypes.h>
#include <stdio.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_lvgl_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

extern const lv_font_t nova_font_11, nova_font_14;

typedef enum {
    FACE, MENU, TIMER, STOPWATCH, STATUS, CLOCK, ALARM, ALARM_ALERT, CLOCK_MENU,
    CLOCK_EDIT, NETWORK, MICROPHONE, WEATHER, CALENDAR, HOME,
    MEMORY, SPEAKER, BATTERY, EDIT_TEXT, HOME_SETUP, EXTRAS, GEMINI, CHAT_FACE, QUICK_SETTINGS, RESET_CONFIRM, WIFI_SETUP
} page_t;
enum { DAY_MINUTES = 1440, DAY_SECONDS = 86400 };

static page_t page;
static lv_obj_t *screen;
static lv_obj_t *wifi_qr;
static bool wifi_qr_visible, first_setup_offered, setup_training;
static lv_obj_t *value;
static lv_obj_t *action;
static lv_obj_t *hour_picker;
static lv_obj_t *minute_picker;
static lv_obj_t *mic_bar;
static lv_obj_t *city_picker;
static lv_obj_t *editor;
static lv_obj_t *editor_message;
static int edit_kind;
static unsigned weather_city;
static unsigned seen_wake_hits;
static int64_t wake_indicator_until;
static bool clock_manually_set;
static bool clock_network_set;
static lv_obj_t *face_mouth;
static lv_obj_t *face_smile;
static lv_obj_t *happy_eyes[2];
static lv_obj_t *sliders[2];
static lv_obj_t *slider_values[2];
static unsigned levels[2] = {100, 82};
static int64_t happy_until;
static int64_t face_entered;
static int64_t save_levels_at;
static int scheduled_page = -1;
static const lv_point_precise_t smile_points[] = {
    {0, 0}, {5, 4}, {11, 8}, {17, 10}, {23, 11}, {29, 10}, {35, 8}, {41, 4}, {46, 0},
};
static const lv_point_precise_t happy_points[] = {
    {0, 35}, {6, 23}, {12, 12}, {18, 5}, {24, 1}, {30, 0},
    {36, 1}, {42, 5}, {48, 12}, {54, 23}, {60, 35},
};
static int64_t wake_muted_until;
static int64_t chat_error_until;
static lv_obj_t *eyes[2];
static bool touch_available;
static bool running[2];
static int64_t elapsed[2];
static int64_t started[2];
static int64_t timer_length = 60000000;
static bool clock_set;
static int64_t clock_offset;
static unsigned alarm_minute = 7 * 60;
static bool alarm_enabled;
static int64_t alarm_due;
static int64_t tone_until;
static page_t alarm_return_page;

static void show(page_t next);

static void navigate(lv_event_t *event)
{
    show((page_t)(uintptr_t)lv_event_get_user_data(event));
}

static lv_obj_t *button(const char *text, int x, int y, int width, lv_event_cb_t callback,
                        void *context)
{
    lv_obj_t *obj = lv_button_create(screen);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, width, 42);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x14343c), 0);
    lv_obj_set_style_text_color(obj, lv_color_hex(0xe4faf9), 0);
    lv_obj_add_event_cb(obj, callback, LV_EVENT_CLICKED, context);
    lv_obj_t *label = lv_label_create(obj);
    lv_label_set_text_static(label, text);
    lv_obj_center(label);
    return label;
}

static void move_button(const char *text, int x, int y, int width, page_t target)
{
    button(text, x, y, width, navigate, (void *)(uintptr_t)target);
}

static void tap_face(lv_event_t *event)
{
    if (page != FACE) return;
    face_entered = esp_timer_get_time();
    happy_until = face_entered + 2000000;
}

static int swipe_target(page_t origin, int dx, int dy)
{
    int distance = abs(dy);
    if (distance < 45 || distance <= abs(dx) * 2) return -1;
    if (origin == FACE) return dy < 0 ? MENU : QUICK_SETTINGS;
    if (origin == MENU && dy > 0) return FACE;
    if (origin == QUICK_SETTINGS && dy < 0) return FACE;
    return -1;
}

static void touch_gesture(lv_event_t *event)
{
    static bool tracking;
    static bool suppress_click;
    static page_t origin;
    static lv_point_t start;
    lv_indev_t *indev = lv_event_get_current_target(event);
    lv_event_code_t code = lv_event_get_code(event);
    if (code == LV_EVENT_PRESSED) {
        suppress_click = false;
        const lv_obj_t *target = lv_event_get_param(event);
        tracking = page == FACE || page == MENU ||
            (page == QUICK_SETTINGS && target != sliders[0] && target != sliders[1]);
        if (tracking) {
            origin = page;
            lv_indev_get_point(indev, &start);
        }
    } else if (code == LV_EVENT_RELEASED && tracking) {
        tracking = false;
        if (origin != page) return;
        lv_point_t end;
        lv_indev_get_point(indev, &end);
        int dx = end.x - start.x, dy = end.y - start.y;
        if (abs(dy) < 45 || abs(dy) <= abs(dx) * 2) return;
        scheduled_page = swipe_target(origin, dx, dy);
        suppress_click = true;
    } else if (suppress_click && (code == LV_EVENT_SHORT_CLICKED || code == LV_EVENT_CLICKED)) {
        lv_indev_stop_processing(indev);
    }
}

static void load_levels(void)
{
    nvs_handle_t handle;
    if (nvs_open("nova_user", NVS_READONLY, &handle) == ESP_OK) {
        uint16_t stored;
        if (nvs_get_u16(handle, "av_levels", &stored) == ESP_OK &&
            (stored >> 8) >= 8 && (stored >> 8) <= 100 && (stored & 255) <= 100) {
            levels[0] = stored >> 8;
            levels[1] = stored & 255;
        }
        uint16_t wake_level;
        if (nvs_get_u16(handle, "wake_sens", &wake_level) == ESP_OK && wake_level <= NOVA_WAKE_HIGH) {
            nova_wake_set_sensitivity(wake_level);
        }
        nvs_close(handle);
    }
}

static void save_levels(void)
{
    nvs_handle_t handle;
    if (nvs_open("nova_user", NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t av = nvs_set_u16(handle, "av_levels", (levels[0] << 8) | levels[1]);
    esp_err_t wake = nvs_set_u16(handle, "wake_sens", nova_wake_sensitivity());
    if (av == ESP_OK && wake == ESP_OK) nvs_commit(handle);
    nvs_close(handle);
}

static void level_changed(lv_event_t *event)
{
    unsigned index = (unsigned)(uintptr_t)lv_event_get_user_data(event);
    lv_obj_t *slider = lv_event_get_target(event);
    levels[index] = lv_slider_get_value(slider);
    if (index == 0) nova_board_brightness(levels[0]);
    else nova_audio_volume(levels[1]);
    lv_label_set_text_fmt(slider_values[index], "%u%%", levels[index]);
    save_levels_at = esp_timer_get_time() + 1500000;
}

static const char *wake_level_label(nova_wake_sensitivity_t level)
{
    static const char *const labels[] = {"Känslighet: Låg", "Känslighet: Medel", "Känslighet: Hög"};
    return labels[level];
}

static void wake_level_changed(lv_event_t *event)
{
    lv_obj_t *slider = lv_event_get_target(event);
    lv_obj_t *label = lv_event_get_user_data(event);
    nova_wake_sensitivity_t level = lv_slider_get_value(slider);
    nova_wake_set_sensitivity(level);
    lv_label_set_text_static(label, wake_level_label(level));
    save_levels_at = esp_timer_get_time() + 1500000;
}

static void time_action(lv_event_t *event)
{
    intptr_t command = (intptr_t)lv_event_get_user_data(event);
    unsigned index = page == TIMER ? 0 : 1;
    int64_t now = esp_timer_get_time();

    if (command == 1) {
        elapsed[index] = 0;
        running[index] = false;
    } else if (command == 2) {
        if (!running[0] && elapsed[0] == 0) {
            timer_length = timer_length >= 600000000 ? 60000000 : timer_length + 60000000;
        }
    } else if (running[index]) {
        elapsed[index] += now - started[index];
        running[index] = false;
    } else {
        if (!index && elapsed[0] >= timer_length) {
            elapsed[0] = 0;
        }
        started[index] = now;
        running[index] = true;
    }
}

static int64_t clock_seconds(int64_t now)
{
    return now / 1000000 + clock_offset;
}

static void schedule_alarm(int64_t now)
{
    int64_t seconds = clock_seconds(now);
    alarm_due = seconds - seconds % DAY_SECONDS + alarm_minute * 60;
    if (alarm_due <= seconds) {
        alarm_due += DAY_SECONDS;
    }
}

typedef enum { SAVE_CLOCK, SAVE_ALARM, DISMISS_ALARM } clock_command_t;

static void clock_action(lv_event_t *event)
{
    clock_command_t command = (clock_command_t)(uintptr_t)lv_event_get_user_data(event);
    int64_t now = esp_timer_get_time();
    if (command == DISMISS_ALARM) {
        tone_until = 0;
        nova_audio_alarm(false);
        show(alarm_return_page);
        return;
    }
    unsigned selected = lv_roller_get_selected(hour_picker) * 60 +
                        lv_roller_get_selected(minute_picker);
    if (command == SAVE_CLOCK) {
        clock_offset = selected * 60 - now / 1000000;
        clock_set = true;
        clock_manually_set = true;
        schedule_alarm(now);
        show(CLOCK);
    } else if (clock_set) {
        alarm_enabled = !alarm_enabled || alarm_minute != selected;
        alarm_minute = selected;
        schedule_alarm(now);
        lv_label_set_text_static(action, alarm_enabled ? "Av" : "Aktivera");
    } else {
        show(CLOCK_EDIT);
    }
}

static void alarm_picker_changed(lv_event_t *event)
{
    if (alarm_enabled) {
        unsigned selected = lv_roller_get_selected(hour_picker) * 60 +
                            lv_roller_get_selected(minute_picker);
        lv_label_set_text_static(action, selected == alarm_minute ? "Av" : "Spara");
    }
}

static lv_obj_t *roller(unsigned count, unsigned selected, int x)
{
    char options[60 * 3];
    for (unsigned i = 0; i < count; ++i) {
        options[i * 3] = '0' + i / 10;
        options[i * 3 + 1] = '0' + i % 10;
        options[i * 3 + 2] = i + 1 == count ? 0 : '\n';
    }
    lv_obj_t *obj = lv_roller_create(screen);
    lv_obj_set_style_text_font(obj, &lv_font_montserrat_24, LV_PART_MAIN);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x14343c), LV_PART_MAIN);
    lv_obj_set_style_text_color(obj, lv_color_hex(0xe4faf9), LV_PART_MAIN);
    lv_obj_set_style_bg_color(obj, lv_color_hex(0x31f8dd), LV_PART_SELECTED);
    lv_obj_set_style_text_color(obj, lv_color_hex(0x071417), LV_PART_SELECTED);
    lv_roller_set_options(obj, options, LV_ROLLER_MODE_INFINITE);
    lv_roller_set_visible_row_count(obj, 3);
    lv_roller_set_selected(obj, selected, LV_ANIM_OFF);
    lv_obj_set_width(obj, 83);
    lv_obj_set_pos(obj, x, 56);
    return obj;
}

static void pair_clicked(lv_event_t *event)
{
    show(WIFI_SETUP);
    nova_network_pair();
}

static void close_wifi_setup(lv_event_t *event)
{
    nova_network_cancel_setup();
    show(FACE);
}

static void reboot_clicked(lv_event_t *event)
{
    esp_restart();
}

static void reset_confirmed(lv_event_t *event)
{
    esp_err_t result = esp_wifi_set_storage(WIFI_STORAGE_FLASH);
    if (result == ESP_OK) result = esp_wifi_restore();
    if (result == ESP_OK) {
        nvs_handle_t settings;
        result = nvs_open("nova_user", NVS_READWRITE, &settings);
        if (result == ESP_OK) {
            result = nvs_erase_all(settings);
            if (result == ESP_OK) result = nvs_commit(settings);
            nvs_close(settings);
        }
    }
    if (result == ESP_OK) esp_restart();
    ESP_LOGE("nova", "Factory reset failed: %s", esp_err_to_name(result));
    lv_label_set_text_static(value, "Kunde inte radera inställningarna.");
}

static void speaker_test(lv_event_t *event)
{
    tone_until = esp_timer_get_time() + 1000000;
    nova_audio_alarm(true);
}

static void wake_training(lv_event_t *event)
{
    nova_wake_begin();
}

static void weather_fetch(lv_event_t *event)
{
    weather_city = lv_dropdown_get_selected(city_picker);
    nova_weather_request(weather_city);
}

enum { EDIT_MEMORY = 4, EDIT_AGENDA };

static page_t editor_parent(void)
{
    if (edit_kind == EDIT_MEMORY) return MEMORY;
    if (edit_kind == EDIT_AGENDA || edit_kind == NOVA_CALENDAR) return CALENDAR;
    return HOME_SETUP;
}

static void open_editor(lv_event_t *event)
{
    edit_kind = (int)(uintptr_t)lv_event_get_user_data(event);
    show(EDIT_TEXT);
}

static void close_editor(lv_event_t *event)
{
    show(editor_parent());
}

static void save_editor(lv_event_t *event)
{
    const char *text = lv_textarea_get_text(editor);
    bool saved;
    if (edit_kind == EDIT_MEMORY || edit_kind == EDIT_AGENDA) {
        saved = nova_note_save(edit_kind == EDIT_AGENDA, text);
    } else {
        saved = nova_integration_set(edit_kind, text);
    }
    if (saved) {
        show(editor_parent());
    } else {
        lv_label_set_text_static(editor_message, "Kontrollera värdet");
    }
}

static void integration_request(lv_event_t *event)
{
    nova_integration_action(page == HOME, lv_event_get_user_data(event) != NULL);
}

static lv_obj_t *face_curve(const lv_point_precise_t *points, unsigned count, int x, int y, int width)
{
    lv_obj_t *line = lv_line_create(screen);
    lv_line_set_points(line, points, count);
    lv_obj_set_pos(line, x, y);
    lv_obj_set_style_line_width(line, width, 0);
    lv_obj_set_style_line_rounded(line, true, 0);
    lv_obj_set_style_line_color(line, lv_color_hex(0x67e6de), 0);
    lv_obj_remove_flag(line, LV_OBJ_FLAG_CLICKABLE);
    return line;
}

static void tile(const char *text, const char *icon, uint32_t color, unsigned index, page_t target)
{
    lv_obj_t *tile_area = lv_obj_create(screen);
    lv_obj_remove_style_all(tile_area);
    lv_obj_remove_flag(tile_area, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(tile_area, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(tile_area, 74, 65);
    lv_obj_set_pos(tile_area, 5 + (index % 3) * 78, 32 + (index / 3) * 68);
    lv_obj_add_event_cb(tile_area, navigate, LV_EVENT_CLICKED, (void *)(uintptr_t)target);

    lv_obj_t *icon_box = lv_obj_create(tile_area);
    lv_obj_remove_style_all(icon_box);
    lv_obj_remove_flag(icon_box, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(icon_box, 46, 43);
    lv_obj_align(icon_box, LV_ALIGN_TOP_MID, 0, 1);
    lv_obj_set_style_bg_opa(icon_box, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(icon_box, lv_color_hex(0x172532), 0);
    lv_obj_set_style_radius(icon_box, 12, 0);

    lv_obj_t *symbol = lv_label_create(icon_box);
    lv_obj_set_style_text_font(symbol, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(symbol, lv_color_hex(color), 0);
    lv_label_set_text_static(symbol, icon);
    lv_obj_center(symbol);

    lv_obj_t *label = lv_label_create(tile_area);
    lv_obj_set_style_text_font(label, &nova_font_11, 0);
    lv_label_set_text_static(label, text);
    lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 48);
}

static void offset_network_clock(int64_t now)
{
    static bool forecast_requested;
    if (!forecast_requested && nova_network_online()) {
        forecast_requested = true;
        nova_weather_request(weather_city);
    }
    if (clock_manually_set || clock_network_set) return;
    time_t epoch = time(NULL);
    if (epoch < 1700000000) return;
    struct tm local;
    localtime_r(&epoch, &local);
    clock_offset = local.tm_hour * 3600 + local.tm_min * 60 + local.tm_sec - now / 1000000;
    clock_set = true;
    clock_network_set = true;
    schedule_alarm(now);
}

static bool start_chat(int64_t now, bool search)
{
    int local_seconds = clock_set ? clock_seconds(now) % DAY_SECONDS : -1;
    if (!(search ? nova_gemini_start_search(local_seconds) : nova_gemini_start(local_seconds))) return false;
    wake_indicator_until = 0;
    show(CHAT_FACE);
    return true;
}

static void gemini_start_clicked(lv_event_t *event)
{
    start_chat(esp_timer_get_time(), lv_event_get_user_data(event) != NULL);
}

static void gemini_stop_clicked(lv_event_t *event)
{
    nova_gemini_stop();
}

static void face_finish_clicked(lv_event_t *event)
{
    nova_gemini_finish_question();
}

static void update_chat_face(int64_t now, nova_voice_phase_t phase)
{
    static const char *labels[] = {"", "Ansluter", "Lyssnar", "Tänker", "Svarar"};
    static const uint32_t colors[] = {0x31f8dd, 0x7ec7ff, 0x31f8dd, 0xa39aff, 0x51e9ff};
    unsigned frame = (now / 100000) % 8;
    unsigned pulse = frame < 4 ? frame : 8 - frame;
    int width = phase == NOVA_VOICE_LISTENING ? 53 : 51;
    int height = 50;
    int shift = 0;
    int mouth_height = 5;
    if (phase == NOVA_VOICE_LISTENING) {
        height = 77 + (int)pulse * 2;
    } else if (phase == NOVA_VOICE_WAITING) {
        height = 49;
        shift = (int)pulse * 3 - 6;
    } else if (phase == NOVA_VOICE_SPEAKING) {
        height = 51;
        mouth_height = 8 + (int)pulse * 5;
    } else {
        height = 78 + (int)pulse * 3;
        mouth_height = 19;
    }
    lv_color_t color = lv_color_hex(colors[phase]);
    for (int i = 0; i < 2; ++i) {
        lv_obj_set_size(eyes[i], width, height);
        lv_obj_set_pos(eyes[i], 72 + i * 96 - width / 2 + shift,
                       98 - height / 2 + (phase == NOVA_VOICE_WAITING ? (i ? 12 : -8) : 0));
        lv_obj_set_style_bg_color(eyes[i], color, 0);
    }
    bool open_mouth = phase == NOVA_VOICE_SPEAKING || phase == NOVA_VOICE_CONNECTING;
    if (open_mouth) {
        lv_obj_add_flag(face_smile, LV_OBJ_FLAG_HIDDEN);
        lv_obj_remove_flag(face_mouth, LV_OBJ_FLAG_HIDDEN);
    } else {
        lv_obj_remove_flag(face_smile, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(face_mouth, LV_OBJ_FLAG_HIDDEN);
    }
    lv_obj_set_width(face_mouth, phase == NOVA_VOICE_CONNECTING ? 19 : 35);
    lv_obj_set_x(face_mouth, phase == NOVA_VOICE_CONNECTING ? 110 : 102);
    lv_obj_set_height(face_mouth, mouth_height);
    lv_obj_set_y(face_mouth, 156 - mouth_height / 2);
    lv_obj_set_style_bg_color(face_mouth, color, 0);
    if (lv_label_get_text(value) != labels[phase]) lv_label_set_text_static(value, labels[phase]);
}

static void refresh(lv_timer_t *timer)
{
    int64_t now = esp_timer_get_time();
    if (scheduled_page >= 0) {
        page_t target = scheduled_page;
        scheduled_page = -1;
        show(target);
        return;
    }
    if (save_levels_at && now >= save_levels_at) {
        save_levels_at = 0;
        save_levels();
    }
    static int64_t next_clock_check;
    if (now >= next_clock_check) {
        offset_network_clock(now);
        next_clock_check = now + 1000000;
    }
    if (!first_setup_offered && page == FACE && nova_network_needs_setup()) {
        first_setup_offered = true;
        show(WIFI_SETUP);
        nova_network_pair();
        return;
    }
    if (page == WIFI_SETUP) {
        char payload[128];
        if (nova_network_online() && wifi_qr_visible) {
            setup_training = !nova_wake_trained();
            show(setup_training ? MICROPHONE : FACE);
        } else if (nova_network_pairing_qr(payload, sizeof(payload))) {
            if (!wifi_qr_visible && lv_qrcode_update(wifi_qr, payload, strlen(payload)) == LV_RESULT_OK) {
                wifi_qr_visible = true;
                lv_obj_remove_flag(wifi_qr, LV_OBJ_FLAG_HIDDEN);
            }
        } else if (wifi_qr_visible) {
            wifi_qr_visible = false;
            lv_obj_add_flag(wifi_qr, LV_OBJ_FLAG_HIDDEN);
        }
        if (page == WIFI_SETUP) {
            const char *hint = nova_network_setup_hint();
            if (strcmp(lv_label_get_text(value), hint)) lv_label_set_text_static(value, hint);
        }
        return;
    }
    if (page == MICROPHONE && setup_training && nova_wake_trained()) {
        show(FACE);
        return;
    }
    unsigned wake_hits = nova_wake_hits();
    if (wake_hits != seen_wake_hits) {
        seen_wake_hits = wake_hits;
        if (page == FACE && now >= wake_muted_until) {
            if (start_chat(now, false)) return;
        } else if (page == MICROPHONE) {
            wake_indicator_until = now + 3000000;
        }
    }
    if (running[0] && elapsed[0] + now - started[0] >= timer_length) {
        elapsed[0] = timer_length;
        running[0] = false;
        ESP_LOGI("nova", "Timer finished");
    }

    if (tone_until && now >= tone_until) {
        tone_until = 0;
        nova_audio_alarm(false);
    }
    if (page != ALARM_ALERT && clock_set && alarm_enabled && clock_seconds(now) >= alarm_due) {
        schedule_alarm(now);
        alarm_return_page = page;
        ESP_LOGI("nova", "Daily alarm triggered");
        tone_until = now + 60000000;
        nova_audio_alarm(true);
        show(ALARM_ALERT);
        return;
    }

    nova_voice_phase_t voice = (page == FACE || page == CHAT_FACE) ?
        nova_gemini_phase() : NOVA_VOICE_IDLE;
    if (page == FACE && voice != NOVA_VOICE_IDLE) {
        show(CHAT_FACE);
        return;
    }
    if (page == CHAT_FACE) {
        nova_voice_phase_t phase = voice;
        if (phase == NOVA_VOICE_IDLE) {
            if (nova_gemini_quota_error()) {
                if (!chat_error_until) chat_error_until = now + 3500000;
                if (now < chat_error_until) {
                    lv_label_set_text_static(value, "Google avvisade sökningen");
                    return;
                }
            }
            wake_muted_until = now + 800000;
            show(FACE);
            return;
        }
        update_chat_face(now, phase);
    } else if (page == FACE) {
        bool asleep = now - face_entered >= 60000000;
        bool happy = now < happy_until;
        bool blink = (now / 100000) % 51 < 2;
        int height = asleep || blink ? 8 : 74;
        for (int i = 0; i < 2; ++i) {
            if (happy) {
                lv_obj_add_flag(eyes[i], LV_OBJ_FLAG_HIDDEN);
                lv_obj_remove_flag(happy_eyes[i], LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_remove_flag(eyes[i], LV_OBJ_FLAG_HIDDEN);
                lv_obj_add_flag(happy_eyes[i], LV_OBJ_FLAG_HIDDEN);
            }
            lv_obj_set_height(eyes[i], height);
            lv_obj_set_y(eyes[i], 103 - height / 2);
        }
        if (asleep) lv_obj_add_flag(face_smile, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(face_smile, LV_OBJ_FLAG_HIDDEN);
    } else if (page == STATUS) {
        static int64_t last_update;
        if (timer && now - last_update < 1000000) {
            return;
        }
        last_update = now;
        int mv = nova_battery_mv();
        char voltage[24] = "-";
        if (mv >= 0) {
            snprintf(voltage, sizeof(voltage), "%d,%03d V", mv / 1000, mv % 1000);
        }
        lv_label_set_text_fmt(value, "CPU: ESP32-C6 / %d MHz\nRAM ledigt: %u KiB\nMaxblock: %u KiB\nBatteri: %s\nTouch: %s",
            CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
            (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
            (unsigned)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024),
            voltage, touch_available ? "ansluten" : "saknas");
    } else if (page == CLOCK) {
        if (clock_set) {
            unsigned seconds = clock_seconds(now) % DAY_SECONDS;
            lv_label_set_text_fmt(value, "%02u:%02u:%02u", seconds / 3600,
                                  seconds / 60 % 60, seconds % 60);
        } else {
            lv_label_set_text_static(value, "--:--:--");
        }
    } else if (page == GEMINI) {
        lv_label_set_text_static(value, nova_gemini_status());

    } else if (page == NETWORK) {
        static int64_t last_update;
        if (!timer || now - last_update > 750000) {
            char info[112];
            nova_network_status(info, sizeof(info));
            lv_label_set_text(value, info);
            last_update = now;
        }
    } else if (page == MICROPHONE) {
        int peak = nova_audio_peak();
        lv_bar_set_value(mic_bar, peak < 0 ? 0 : peak, LV_ANIM_OFF);
        lv_label_set_text_static(value, peak < 0 ? "Mikrofon ej redo" :
                                 now < wake_indicator_until ? "Hej Nova: igenkänd" : nova_wake_status());
    } else if (page == BATTERY) {
        static int64_t last_update;
        if (!timer || now - last_update > 1000000) {
            int mv = nova_battery_mv();
            if (mv < 2400) lv_label_set_text_static(value, "Batterispänning saknas");
            else lv_label_set_text_fmt(value, "%d,%03d V", mv / 1000, mv % 1000);
            last_update = now;
        }
    } else if (page == WEATHER || page == CALENDAR || page == HOME) {
        static int64_t last_update;
        if (!timer || now - last_update > 500000) {
            char info[400];
            if (page == WEATHER) nova_weather_status(info, sizeof(info));
            else nova_integration_status(page == HOME, info, sizeof(info));
            lv_label_set_text(value, info);
            last_update = now;
        }
    } else if (page == TIMER || page == STOPWATCH) {
        unsigned index = page == TIMER ? 0 : 1;
        int64_t duration = elapsed[index] + (running[index] ? now - started[index] : 0);
        int64_t seconds = index ? duration / 1000000 : (timer_length - duration + 999999) / 1000000;
        lv_label_set_text_fmt(value, "%02" PRId64 ":%02" PRId64, seconds / 60, seconds % 60);
        lv_label_set_text_static(action, running[index] ? "Paus" : "Start");
    }
}

static void show(page_t next)
{
    if (next != page && (next == MICROPHONE || page == MICROPHONE)) {
        if (next != MICROPHONE) {
            nova_wake_cancel();
            setup_training = false;
        }
        nova_audio_meter(next == MICROPHONE);
    }
    lv_obj_clean(screen);
    if (next == CHAT_FACE) {
        chat_error_until = 0;
        ESP_LOGI("nova_face", "Conversation face");
    }
    else if (page == CHAT_FACE && next == FACE) ESP_LOGI("nova_face", "Home face");
    page = next;
    static const char *titles[] = {"", "NOVA OS", "Timer", "Stoppur", "System", "Klocka", "Alarm", "Alarm", "Klocka", "Tid", "Kommunikation", "Mikrofon",
        "Väder", "Kalender", "Smart hem", "Minne", "Högtalare", "Batteri", "Redigera", "Home Assistant",
        "Inställningar", "Gemini Live", "", "Snabbinställningar", "Fabriksåterställning", "Anslut till Wi-Fi"};
    lv_obj_t *heading = NULL;
    if (titles[page][0]) {
        heading = lv_label_create(screen);
        lv_label_set_text_static(heading, titles[page]);
        if (page == MENU) {
            lv_obj_set_pos(heading, 10, 7);
            lv_obj_set_style_text_color(heading, lv_color_hex(0x67e6de), 0);
        } else {
            lv_obj_align(heading, LV_ALIGN_TOP_MID, 0, 20);
        }
    }
    lv_obj_set_style_bg_color(screen, lv_color_hex(
        page == MENU || page == FACE || page == CHAT_FACE || page == QUICK_SETTINGS ? 0x09131d : 0x071417), 0);

    if (page == FACE || page == CHAT_FACE) {
        for (int i = 0; i < 2; ++i) {
            eyes[i] = lv_button_create(screen);
            lv_obj_set_pos(eyes[i], 47 + i * 96, 65);
            lv_obj_set_width(eyes[i], 51);
            lv_obj_set_style_radius(eyes[i], 17, 0);
            lv_obj_set_style_bg_color(eyes[i], lv_color_hex(0x67e6de), 0);
            lv_obj_set_style_shadow_width(eyes[i], 0, 0);
            if (page == CHAT_FACE) {
                lv_obj_add_event_cb(eyes[i], face_finish_clicked, LV_EVENT_CLICKED, NULL);
                lv_obj_add_event_cb(eyes[i], gemini_stop_clicked, LV_EVENT_LONG_PRESSED, NULL);
            } else {
                lv_obj_remove_flag(eyes[i], LV_OBJ_FLAG_CLICKABLE);
            }
        }
        face_smile = face_curve(smile_points, sizeof(smile_points) / sizeof(smile_points[0]),
                                97, 152, 6);
        if (page == FACE) {
            face_entered = esp_timer_get_time();
            for (int i = 0; i < 2; ++i) {
                happy_eyes[i] = face_curve(happy_points, sizeof(happy_points) / sizeof(happy_points[0]),
                                           42 + i * 96, 80, 10);
            }
        } else {
            face_mouth = lv_obj_create(screen);
            lv_obj_remove_style_all(face_mouth);
            lv_obj_remove_flag(face_mouth, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_pos(face_mouth, 100, 153);
            lv_obj_set_size(face_mouth, 40, 5);
            lv_obj_set_style_radius(face_mouth, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_opa(face_mouth, LV_OPA_COVER, 0);
            value = lv_label_create(screen);
            lv_obj_align(value, LV_ALIGN_BOTTOM_MID, 0, -31);
        }
    } else if (page == MENU) {
        lv_obj_t *network_icon = lv_label_create(screen);
        lv_label_set_text_static(network_icon, LV_SYMBOL_WIFI);
        lv_obj_set_style_text_color(network_icon,
            lv_color_hex(nova_network_online() ? 0x67e6de : 0x798795), 0);
        lv_obj_align(network_icon, LV_ALIGN_TOP_RIGHT, -10, 7);
        tile("NOVA AI", LV_SYMBOL_CALL, 0x67e6de, 0, GEMINI);
        tile("Klocka", LV_SYMBOL_BELL, 0x9ebdff, 1, CLOCK_MENU);
        tile("Väder", LV_SYMBOL_IMAGE, 0xffc867, 2, WEATHER);
        tile("Kalender", LV_SYMBOL_LIST, 0xff9f9e, 3, CALENDAR);
        tile("Smart hem", LV_SYMBOL_HOME, 0x8fe6ac, 4, HOME);
        tile("Minne", LV_SYMBOL_DIRECTORY, 0xbca3ff, 5, MEMORY);
        tile("Mikrofon", LV_SYMBOL_AUDIO, 0xffd69a, 6, MICROPHONE);
        tile("Nätverk", LV_SYMBOL_WIFI, 0x6adef3, 7, NETWORK);
        tile("Inställningar", LV_SYMBOL_SETTINGS, 0xc3cfdd, 8, EXTRAS);
    } else if (page == QUICK_SETTINGS) {
        const char *labels[] = {"Ljusstyrka", "Ljudstyrka"};
        for (unsigned i = 0; i < 2; ++i) {
            int y = 55 + i * 77;
            lv_obj_t *label = lv_label_create(screen);
            lv_label_set_text_static(label, labels[i]);
            lv_obj_set_pos(label, 22, y);
            slider_values[i] = lv_label_create(screen);
            lv_label_set_text_fmt(slider_values[i], "%u%%", levels[i]);
            lv_obj_align(slider_values[i], LV_ALIGN_TOP_RIGHT, -22, y);
            sliders[i] = lv_slider_create(screen);
            lv_obj_set_pos(sliders[i], 24, y + 28);
            lv_obj_set_size(sliders[i], 192, 16);
            lv_slider_set_range(sliders[i], i == 0 ? 8 : 0, 100);
            lv_slider_set_value(sliders[i], levels[i], LV_ANIM_OFF);
            lv_obj_set_style_bg_color(sliders[i], lv_color_hex(0x2a3947), LV_PART_MAIN);
            lv_obj_set_style_bg_color(sliders[i], lv_color_hex(0x67e6de), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(sliders[i], lv_color_hex(0xe4faf9), LV_PART_KNOB);
            lv_obj_add_event_cb(sliders[i], level_changed, LV_EVENT_VALUE_CHANGED, (void *)(uintptr_t)i);
        }
        lv_obj_t *hint = lv_label_create(screen);
        lv_label_set_text_static(hint, LV_SYMBOL_UP "  Svep upp");
        lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -16);
    } else if (page == EXTRAS) {
        move_button("Batteri", 15, 60, 101, BATTERY);
        move_button("System", 124, 60, 101, STATUS);
        move_button("Högtalare", 15, 112, 101, SPEAKER);
        move_button("Meny", 55, 181, 130, MENU);
    } else if (page == GEMINI) {
        value = lv_label_create(screen);
        lv_obj_set_width(value, 210);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(value, LV_ALIGN_CENTER, 0, -22);
        button("Prata", 15, 120, 101, gemini_start_clicked, NULL);
        button("Sök", 124, 120, 101, gemini_start_clicked, (void *)1);
        move_button("Meny", 55, 181, 130, MENU);
    } else if (page == WEATHER || page == CALENDAR || page == HOME) {
        value = lv_label_create(screen);
        lv_obj_set_width(value, 211);
        lv_obj_set_height(value, page == WEATHER ? 81 : 80);
        lv_label_set_long_mode(value, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, page == WEATHER ? 100 : 56);
        if (page == WEATHER) {
            city_picker = lv_dropdown_create(screen);
            lv_dropdown_set_options_static(city_picker, "Stockholm\nGöteborg\nMalmö\nUmeå");
            lv_dropdown_set_selected(city_picker, weather_city);
            lv_obj_set_pos(city_picker, 15, 52);
            lv_obj_set_width(city_picker, 210);
            button("Hämta", 124, 185, 101, weather_fetch, NULL);
        } else if (page == CALENDAR) {
            button("Google iCal", 124, 142, 101, open_editor, (void *)NOVA_CALENDAR);
            button("Lokala noter", 15, 142, 101, open_editor, (void *)EDIT_AGENDA);
            button("Hämta", 124, 188, 101, integration_request, NULL);
        } else {
            button("På", 15, 108, 101, integration_request, (void *)1);
            button("Av", 124, 108, 101, integration_request, NULL);
            move_button("Ställ in", 124, 185, 101, HOME_SETUP);
        }
        move_button("Meny", 15, 185, 101, MENU);
    } else if (page == HOME_SETUP) {
        button("HTTPS-adress", 15, 55, 144, open_editor, (void *)NOVA_HOME_URL);
        button("Enhet", 15, 101, 144, open_editor, (void *)NOVA_HOME_ENTITY);
        button("Token", 15, 147, 144, open_editor, (void *)NOVA_HOME_TOKEN);
        move_button("Tillbaka", 174, 193, 61, HOME);
    } else if (page == EDIT_TEXT) {
        const char *hints[] = {"Googles privata iCal-adress", "https://...",
                               "light.lampa / switch.uttag", "Home Assistant-token",
                               "Personlig anteckning", "Datum och anteckning"};
        lv_label_set_text_static(heading, hints[edit_kind]);
        lv_obj_align(heading, LV_ALIGN_TOP_MID, 0, 5);
        editor_message = heading;
        editor = lv_textarea_create(screen);
        lv_obj_set_size(editor, 222, 42);
        lv_obj_set_pos(editor, 9, 25);
        lv_textarea_set_one_line(editor, true);
        lv_textarea_set_max_length(editor, edit_kind == EDIT_MEMORY || edit_kind == EDIT_AGENDA ? 100 : 511);
        if (edit_kind == EDIT_MEMORY || edit_kind == EDIT_AGENDA) {
            char saved[402];
            if (nova_note_load(edit_kind == EDIT_AGENDA, saved, sizeof(saved))) lv_textarea_set_text(editor, saved);
        } else if (edit_kind == NOVA_CALENDAR || edit_kind == NOVA_HOME_TOKEN) {
            lv_textarea_set_password_mode(editor, true);
        }
        button("Avbryt", 10, 70, 105, close_editor, NULL);
        button("Spara", 125, 70, 105, save_editor, NULL);
        lv_obj_t *keyboard = lv_keyboard_create(screen);
        lv_obj_set_size(keyboard, 240, 120);
        lv_keyboard_set_textarea(keyboard, editor);
        lv_obj_add_event_cb(keyboard, save_editor, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(keyboard, close_editor, LV_EVENT_CANCEL, NULL);
    } else if (page == MEMORY || page == BATTERY || page == SPEAKER) {
        value = lv_label_create(screen);
        lv_obj_set_width(value, 210);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 75);
        if (page == MEMORY) {
            char saved[402];
            bool ok = nova_note_load(false, saved, sizeof(saved));
            lv_label_set_text(value, !ok ? "Minnet kunde inte läsas." : saved[0] ? saved : "Ingen anteckning sparad.");
            button("Redigera", 124, 181, 101, open_editor, (void *)EDIT_MEMORY);
        } else if (page == SPEAKER) {
            button("Testljud", 124, 181, 101, speaker_test, NULL);
        } else {
            move_button("System", 124, 181, 101, STATUS);
        }
        move_button("Meny", 15, 181, 101, MENU);
    } else if (page == CLOCK_MENU) {
        move_button("Klocka", 15, 60, 101, CLOCK);
        move_button("Alarm", 124, 60, 101, ALARM);
        move_button("Timer", 15, 112, 101, TIMER);
        move_button("Stoppur", 124, 112, 101, STOPWATCH);
        move_button("Meny", 55, 181, 130, MENU);
    } else if (page == NETWORK || page == MICROPHONE) {
        value = lv_label_create(screen);
        lv_obj_set_width(value, 210);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 62);
        if (page == NETWORK) {
            button("Anslut Wi-Fi", 124, 176, 101, pair_clicked, NULL);
        } else {
            button("Träna fras", 124, 176, 101, wake_training, NULL);
            mic_bar = lv_bar_create(screen);
            lv_bar_set_range(mic_bar, 0, 12000);
            lv_obj_set_size(mic_bar, 175, 8);
            lv_obj_align(mic_bar, LV_ALIGN_TOP_MID, 0, 96);
            lv_obj_set_style_bg_color(mic_bar, lv_color_hex(0x31f8dd), LV_PART_INDICATOR);

            lv_obj_t *label = lv_label_create(screen);
            lv_label_set_text_static(label, wake_level_label(nova_wake_sensitivity()));
            lv_obj_align(label, LV_ALIGN_TOP_MID, 0, 114);

            lv_obj_t *slider = lv_slider_create(screen);
            lv_obj_set_size(slider, 166, 12);
            lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, 146);
            lv_slider_set_range(slider, NOVA_WAKE_LOW, NOVA_WAKE_HIGH);
            lv_slider_set_value(slider, nova_wake_sensitivity(), LV_ANIM_OFF);
            lv_obj_set_style_bg_color(slider, lv_color_hex(0x31f8dd), LV_PART_INDICATOR);
            lv_obj_set_style_bg_color(slider, lv_color_hex(0xe4faf9), LV_PART_KNOB);
            lv_obj_add_event_cb(slider, wake_level_changed, LV_EVENT_VALUE_CHANGED, label);
        }
        move_button("Meny", 15, 176, 101, MENU);
    } else if (page == STATUS) {
        value = lv_label_create(screen);
        lv_obj_set_pos(value, 20, 52);
        button("Starta om", 15, 137, 101, reboot_clicked, NULL);
        move_button("Återställ", 124, 137, 101, RESET_CONFIRM);
        move_button("Tillbaka", 55, 188, 130, EXTRAS);
    } else if (page == RESET_CONFIRM) {
        value = lv_label_create(screen);
        lv_obj_set_width(value, 208);
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 60);
        lv_label_set_text_static(value, "Raderar Wi-Fi, sparade uppgifter och inställningar. NOVA startar sedan om.");
        move_button("Avbryt", 15, 172, 101, STATUS);
        button("Radera allt", 124, 172, 101, reset_confirmed, NULL);
    } else if (page == WIFI_SETUP) {
        wifi_qr_visible = false;
        wifi_qr = lv_qrcode_create(screen);
        lv_qrcode_set_size(wifi_qr, 100);
        lv_obj_set_style_outline_width(wifi_qr, 9, 0);
        lv_obj_set_style_outline_color(wifi_qr, lv_color_white(), 0);
        lv_obj_align(wifi_qr, LV_ALIGN_TOP_MID, 0, 52);
        lv_obj_add_flag(wifi_qr, LV_OBJ_FLAG_HIDDEN);
        value = lv_label_create(screen);
        lv_label_set_text_static(value, "Förbereder Wi-Fi…");
        lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_font(value, &nova_font_11, 0);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 161);
        button("Stäng", 15, 192, 101, close_wifi_setup, NULL);
        button("Starta QR", 124, 192, 101, pair_clicked, NULL);
    } else if (page == ALARM_ALERT) {
        lv_obj_set_style_text_color(heading, lv_color_hex(0x31f8dd), 0);
        lv_obj_set_style_text_font(heading, &lv_font_montserrat_24, 0);
        lv_obj_center(heading);
        button("Kvittera", 55, 181, 130, clock_action, (void *)DISMISS_ALARM);
    } else if (page == CLOCK) {
        value = lv_label_create(screen);
        lv_obj_set_style_text_font(value, &lv_font_montserrat_24, 0);
        lv_obj_align(value, LV_ALIGN_CENTER, 0, -10);
        move_button("Klocka", 15, 176, 101, CLOCK_MENU);
        move_button("Redigera", 124, 176, 101, CLOCK_EDIT);
    } else if (page == CLOCK_EDIT || page == ALARM) {
        unsigned minute = page == ALARM ? alarm_minute :
            (clock_set ? (clock_seconds(esp_timer_get_time()) % DAY_SECONDS) / 60 : 0);
        hour_picker = roller(24, minute / 60, 30);
        minute_picker = roller(60, minute % 60, 127);
        move_button("Klocka", 15, 176, 101, CLOCK_MENU);
        if (page == ALARM) {
            action = button(alarm_enabled ? "Av" : "Aktivera", 124, 176, 101,
                            clock_action, (void *)SAVE_ALARM);
            lv_obj_add_event_cb(hour_picker, alarm_picker_changed, LV_EVENT_VALUE_CHANGED, NULL);
            lv_obj_add_event_cb(minute_picker, alarm_picker_changed, LV_EVENT_VALUE_CHANGED, NULL);
        } else {
            button("Spara", 124, 176, 101, clock_action, (void *)SAVE_CLOCK);
        }
    } else {
        value = lv_label_create(screen);
        lv_obj_set_style_text_font(value, &lv_font_montserrat_24, 0);
        lv_obj_align(value, LV_ALIGN_TOP_MID, 0, 55);
        action = button("Start", 15, 103, 101, time_action, NULL);
        button("Noll", 124, 103, 101, time_action, (void *)1);
        move_button("Klocka", 15, 176, 101, CLOCK_MENU);
        if (page == TIMER) {
            button("+1 min", 124, 176, 101, time_action, (void *)2);
        }
    }
    refresh(NULL);
}

void app_main(void)
{
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1);
    tzset();
    nova_services_init();
    nova_wake_init();
    load_levels();
    nova_audio_volume(levels[1]);
    touch_available = nova_board_init();
    nova_board_brightness(levels[0]);
    nova_network_init();
    nova_gemini_init();
    if (lvgl_port_lock(0)) {
        screen = lv_screen_active();
        lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_flag(screen, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_PRESS_LOCK);
        lv_obj_add_event_cb(screen, tap_face, LV_EVENT_CLICKED, NULL);
        for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev)) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                lv_indev_add_event_cb(indev, touch_gesture, LV_EVENT_PRESSED, NULL);
                lv_indev_add_event_cb(indev, touch_gesture, LV_EVENT_RELEASED, NULL);
                lv_indev_add_event_cb(indev, touch_gesture, LV_EVENT_SHORT_CLICKED, NULL);
                lv_indev_add_event_cb(indev, touch_gesture, LV_EVENT_CLICKED, NULL);
            }
        }
        lv_obj_set_style_bg_color(screen, lv_color_hex(0x071417), 0);
        lv_obj_set_style_text_color(screen, lv_color_hex(0xe4faf9), 0);
        lv_obj_set_style_text_font(screen, &nova_font_14, 0);
        show(FACE);
        lv_timer_create(refresh, 100, NULL);
        lvgl_port_unlock();
    }
    for (unsigned sample = 0; sample < 4; ++sample) {
        ESP_LOGI("nova", "startup test %u: CST816S=%s, internal heap=%u, largest block=%u",
                 sample, touch_available ? "ready" : "unavailable",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}
