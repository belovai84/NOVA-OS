#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    NOVA_VOICE_IDLE, NOVA_VOICE_CONNECTING, NOVA_VOICE_LISTENING,
    NOVA_VOICE_WAITING, NOVA_VOICE_SPEAKING
} nova_voice_phase_t;

nova_voice_phase_t nova_gemini_phase(void);
void nova_gemini_init(void);
bool nova_gemini_start(int local_seconds);
bool nova_gemini_start_search(int local_seconds);
bool nova_gemini_quota_error(void);
void nova_gemini_finish_question(void);
void nova_gemini_stop(void);
const char *nova_gemini_status(void);
bool nova_gemini_listening(void);
bool nova_gemini_speaking(void);
void nova_gemini_record(const int16_t *samples, size_t count);
size_t nova_gemini_play(int16_t *samples, size_t capacity);
