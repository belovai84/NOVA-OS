#pragma once
#include <stdbool.h>
#include <stddef.h>

void nova_services_init(void);
bool nova_note_load(bool calendar, char *text, size_t size);
bool nova_note_save(bool calendar, const char *text);
const char *nova_weather_city(unsigned city);
void nova_weather_request(unsigned city);
void nova_weather_status(char *text, size_t size);
