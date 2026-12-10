// Temporary wrapper around ESP32-BLE-Env to forward raw BLE adverts to bleproxy
// Upstream this would be a small callback hook in ESP32-BLE-Env.
// See LICENSE file for details (GPL 3.0)

#include "revk.h"
#ifdef CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_gap.h"
#include "bleproxy.h"

static ble_gap_event_fn *bleproxy_upstream_cb = NULL;

static int
bleproxy_gap_cb (struct ble_gap_event *event, void *arg)
{
   if (event && event->type == BLE_GAP_EVENT_DISC)
   {
      bleproxy_on_disc (event);
      if (!bleenable)
         return 0;              // Skip BLE sensor tracking when only ble.proxy is enabled
   }
   return bleproxy_upstream_cb ? bleproxy_upstream_cb (event, arg) : 0;
}

static int
bleproxy_ble_gap_disc (uint8_t own_addr_type, int32_t duration_ms,
                       const struct ble_gap_disc_params *disc_params, ble_gap_event_fn *cb, void *cb_arg)
{
   bleproxy_upstream_cb = cb;
   return ble_gap_disc (own_addr_type, duration_ms, disc_params, bleproxy_gap_cb, cb_arg);
}

#define ble_gap_disc bleproxy_ble_gap_disc
#include "../ESP32-BLE-Env/main/bleenv.c"
#undef ble_gap_disc
#endif
