#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum { NOVA_CALENDAR, NOVA_HOME_URL, NOVA_HOME_ENTITY, NOVA_HOME_TOKEN } nova_setting_t;
bool nova_integration_set(nova_setting_t setting, const char *text);
void nova_integration_action(bool home, bool on);
void nova_integration_status(bool home, char *text, size_t size);
