// Passive ESPHome Native API Bluetooth proxy (TCP port 6053)
// See LICENSE file for details (GPL 3.0)

#ifndef BLEPROXY_H
#define BLEPROXY_H

#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_gap.h"

void bleproxy_run (void);
void bleproxy_on_disc (const struct ble_gap_event *event);
#endif

#endif
