#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    NOVA_WAKE_LOW, NOVA_WAKE_MEDIUM, NOVA_WAKE_HIGH
} nova_wake_sensitivity_t;

void nova_wake_init(void);
void nova_wake_set_sensitivity(nova_wake_sensitivity_t level);
nova_wake_sensitivity_t nova_wake_sensitivity(void);
void nova_wake_begin(void);
void nova_wake_cancel(void);
bool nova_wake_active(void);
bool nova_wake_trained(void);
void nova_wake_feed(const int16_t *pcm, size_t count);
void nova_wake_reset_capture(void);
unsigned nova_wake_hits(void);
const char *nova_wake_status(void);
