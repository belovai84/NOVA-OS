#pragma once
#include <stddef.h>
#include <stdbool.h>

void nova_network_init(void);
void nova_network_pair(void);
void nova_network_status(char *text, size_t size);
bool nova_network_online(void);
bool nova_network_needs_setup(void);
bool nova_network_pairing_qr(char *text, size_t size);
void nova_network_cancel_setup(void);
const char *nova_network_setup_hint(void);
