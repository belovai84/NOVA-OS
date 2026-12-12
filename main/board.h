#pragma once
#include <stdbool.h>

bool nova_board_init(void);
int nova_battery_mv(void);
void nova_board_brightness(unsigned percent);
