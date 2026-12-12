#pragma once
#include <stdbool.h>
#include "driver/i2c_master.h"

void nova_audio_init(i2c_master_bus_handle_t bus);
void nova_audio_alarm(bool enabled);
void nova_audio_meter(bool enabled);
int nova_audio_peak(void);
void nova_audio_notify(void);
void nova_audio_volume(unsigned percent);
