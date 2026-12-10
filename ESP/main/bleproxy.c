// Passive ESPHome Native API Bluetooth proxy (TCP port 6053)
// See LICENSE file for details (GPL 3.0)

#include "revk.h"
#ifdef CONFIG_BT_NIMBLE_ENABLED

#include <errno.h>
#include "esp_mac.h"
#include "mdns.h"
#include "bleproxy.h"

static const char TAG[] = "bleproxy";

#define BLEPROXY_PORT            6053
#define BLEPROXY_ESPHOME_VERSION "2026.6.0"
#define BLEPROXY_MAX_CLIENTS     2
#define BLEPROXY_RING_SIZE       32
#define BLEPROXY_BATCH_MAX       12
#define BLEPROXY_RX_BUF          256
#define BLEPROXY_IDLE_TIMEOUT    90
#define BLEPROXY_FEATURES        ((1u << 0) | (1u << 5))        // PASSIVE_SCAN | RAW_ADVERTISEMENTS

enum
{
   MSG_HELLO_REQ = 1,
   MSG_HELLO_RESP = 2,
   MSG_AUTH_REQ = 3,
   MSG_AUTH_RESP = 4,
   MSG_DISCONNECT_REQ = 5,
   MSG_DISCONNECT_RESP = 6,
   MSG_PING_REQ = 7,
   MSG_PING_RESP = 8,
   MSG_DEVICE_INFO_REQ = 9,
   MSG_DEVICE_INFO_RESP = 10,
   MSG_LIST_ENTITIES_REQ = 11,
   MSG_LIST_ENTITIES_DONE = 19,
   MSG_SUBSCRIBE_STATES_REQ = 20,
   MSG_SUBSCRIBE_BLE_REQ = 66,
   MSG_UNSUBSCRIBE_BLE_REQ = 87,
   MSG_BLE_RAW_ADS_RESP = 93,
};

typedef struct
{
   uint64_t mac48;
   int8_t rssi;
   uint8_t addr_type;
   uint8_t len;
   uint8_t data[31];
} bleproxy_ad_t;

typedef struct
{
   int fd;
   uint8_t subscribed;
   uint32_t last_rx;
   uint8_t rx[BLEPROXY_RX_BUF];
   size_t rx_len;
} client_t;

typedef struct
{
   uint8_t *buf;
   size_t cap;
   size_t len;
} pb_t;

static portMUX_TYPE ring_mux = portMUX_INITIALIZER_UNLOCKED;
static bleproxy_ad_t *ring = NULL;
static uint32_t ring_head = 0,
   ring_tail = 0;
static volatile int sub_count = 0;

static void
pb_varint (pb_t *p, uint64_t v)
{
   do
   {
      uint8_t b = (uint8_t) (v & 0x7F);
      v >>= 7;
      if (v)
         b |= 0x80;
      if (p->len < p->cap)
         p->buf[p->len++] = b;
   }
   while (v);
}

static void
pb_u (pb_t *p, uint32_t field, uint64_t v)
{
   pb_varint (p, (uint64_t) field << 3);
   pb_varint (p, v);
}

static void
pb_s32 (pb_t *p, uint32_t field, int32_t v)
{
   pb_u (p, field, ((uint32_t) v << 1) ^ (uint32_t) (v >> 31));
}

static void
pb_bytes (pb_t *p, uint32_t field, const void *data, size_t n)
{
   if (!n)
      return;
   pb_varint (p, ((uint64_t) field << 3) | 2);
   pb_varint (p, n);
   if (p->len + n <= p->cap)
   {
      memcpy (p->buf + p->len, data, n);
      p->len += n;
   }
}

static void
pb_str (pb_t *p, uint32_t field, const char *s)
{
   if (s && *s)
      pb_bytes (p, field, s, strlen (s));
}

void
bleproxy_on_disc (const struct ble_gap_event *event)
{
   if (!ring || !sub_count || !event || event->type != BLE_GAP_EVENT_DISC)
      return;
   uint8_t len = event->disc.length_data;
   if (len > 31)
      return;
   const uint8_t *a = event->disc.addr.val;
   uint64_t mac48 = ((uint64_t) a[5] << 40) | ((uint64_t) a[4] << 32) | ((uint64_t) a[3] << 24) |
      ((uint64_t) a[2] << 16) | ((uint64_t) a[1] << 8) | a[0];

   taskENTER_CRITICAL (&ring_mux);
   if (ring_head - ring_tail >= BLEPROXY_RING_SIZE)
      ring_tail++;
   bleproxy_ad_t *slot = &ring[ring_head++ & (BLEPROXY_RING_SIZE - 1)];
   slot->mac48 = mac48;
   slot->rssi = event->disc.rssi;
   slot->addr_type = event->disc.addr.type;
   slot->len = len;
   if (len)
      memcpy (slot->data, event->disc.data, len);
   taskEXIT_CRITICAL (&ring_mux);
}

static void
client_close (client_t *c)
{
   if (c->fd >= 0)
   {
      close (c->fd);
      c->fd = -1;
   }
   if (c->subscribed)
   {
      c->subscribed = 0;
      if (sub_count > 0)
         sub_count--;
   }
   c->rx_len = 0;
}

static int
send_all (int fd, const uint8_t *buf, size_t len)
{
   for (size_t sent = 0; sent < len;)
   {
      ssize_t n = send (fd, buf + sent, len - sent, 0);
      if (n > 0)
         sent += (size_t) n;
      else if (n < 0 && errno == EINTR)
         continue;
      else
         return -1;
   }
   return 0;
}

static int
send_msg (int fd, uint32_t type, const uint8_t *payload, size_t len)
{
   uint8_t hdr[24];
   pb_t h = { hdr, sizeof (hdr), 0 };
   hdr[h.len++] = 0x00;
   pb_varint (&h, len);
   pb_varint (&h, type);
   if (send_all (fd, hdr, h.len) < 0)
      return -1;
   return len ? send_all (fd, payload, len) : 0;
}

static int
decode_varint (const uint8_t *buf, size_t len, size_t *pos, uint64_t *out)
{
   uint64_t v = 0;
   size_t i = *pos;
   for (int shift = 0; i < len; shift += 7)
   {
      if (shift >= 64)
         return -1;
      uint8_t b = buf[i++];
      v |= (uint64_t) (b & 0x7F) << shift;
      if (!(b & 0x80))
      {
         *pos = i;
         *out = v;
         return 1;
      }
   }
   return 0;
}

static void
format_mac (char out[18], const uint8_t m[6])
{
   snprintf (out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static int
handle_msg (client_t *c, uint64_t mtype)
{
   uint8_t out_buf[256];
   pb_t out = { out_buf, sizeof (out_buf), 0 };
   const char *app = (revk_app && *revk_app) ? revk_app : "ESP32";
   const char *node = (hostname && *hostname) ? hostname : revk_id;
   const char *friendly = (instance && *instance) ? instance : node;

   switch (mtype)
   {
   case MSG_HELLO_REQ:
      {
         char info[64];
         snprintf (info, sizeof (info), "%s BLE Proxy", app);
         pb_u (&out, 1, 1);
         pb_u (&out, 2, 10);
         pb_str (&out, 3, info);
         pb_str (&out, 4, node);
         return send_msg (c->fd, MSG_HELLO_RESP, out.buf, out.len);
      }
   case MSG_AUTH_REQ:
      return send_msg (c->fd, MSG_AUTH_RESP, NULL, 0);
   case MSG_DISCONNECT_REQ:
      send_msg (c->fd, MSG_DISCONNECT_RESP, NULL, 0);
      return -1;
   case MSG_PING_REQ:
      return send_msg (c->fd, MSG_PING_RESP, NULL, 0);
   case MSG_DEVICE_INFO_REQ:
      {
         char mac_str[18],
           bt_str[18],
           model_str[64];
         uint8_t bt_mac[6];
         format_mac (mac_str, revk_mac);
         if (esp_read_mac (bt_mac, ESP_MAC_BT) != ESP_OK)
            memcpy (bt_mac, revk_mac, 6);
         format_mac (bt_str, bt_mac);
         snprintf (model_str, sizeof (model_str), "%s%s", app, revk_build_suffix);
         pb_str (&out, 2, node);
         pb_str (&out, 3, mac_str);
         pb_str (&out, 4, BLEPROXY_ESPHOME_VERSION);
         pb_str (&out, 6, model_str);
         pb_str (&out, 12, "RevK");
         pb_str (&out, 13, friendly);
         pb_u (&out, 15, BLEPROXY_FEATURES);
         pb_str (&out, 18, bt_str);
         return send_msg (c->fd, MSG_DEVICE_INFO_RESP, out.buf, out.len);
      }
   case MSG_LIST_ENTITIES_REQ:
      return send_msg (c->fd, MSG_LIST_ENTITIES_DONE, NULL, 0);
   case MSG_SUBSCRIBE_STATES_REQ:
      return 0;
   case MSG_SUBSCRIBE_BLE_REQ:
      if (!c->subscribed)
      {
         c->subscribed = 1;
         sub_count++;
      }
      return 0;
   case MSG_UNSUBSCRIBE_BLE_REQ:
      if (c->subscribed)
      {
         c->subscribed = 0;
         if (sub_count > 0)
            sub_count--;
      }
      return 0;
   default:
      return 0;
   }
}

static void
client_recv (client_t *c)
{
   if (c->rx_len >= sizeof (c->rx))
   {
      client_close (c);
      return;
   }
   ssize_t n = recv (c->fd, c->rx + c->rx_len, sizeof (c->rx) - c->rx_len, 0);
   if (n <= 0)
   {
      if (!(n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)))
         client_close (c);
      return;
   }
   c->rx_len += (size_t) n;
   c->last_rx = uptime ();

   while (c->rx_len >= 3)
   {
      if (c->rx[0] != 0x00)
      {
         client_close (c);
         return;
      }
      size_t pos = 1;
      uint64_t plen = 0,
        mtype = 0;
      int r = decode_varint (c->rx, c->rx_len, &pos, &plen);
      if (r <= 0)
      {
         if (r < 0)
            client_close (c);
         return;
      }
      r = decode_varint (c->rx, c->rx_len, &pos, &mtype);
      if (r <= 0)
      {
         if (r < 0)
            client_close (c);
         return;
      }
      if (plen > sizeof (c->rx) - pos)
      {
         client_close (c);
         return;
      }
      size_t end = pos + (size_t) plen;
      if (end > c->rx_len)
         return;
      if (handle_msg (c, mtype) < 0)
      {
         client_close (c);
         return;
      }
      if (end < c->rx_len)
         memmove (c->rx, c->rx + end, c->rx_len - end);
      c->rx_len -= end;
   }
}

static void
flush_ads (client_t *clients, uint8_t *payload, size_t payload_cap)
{
   bleproxy_ad_t batch[BLEPROXY_BATCH_MAX];
   size_t count = 0;

   taskENTER_CRITICAL (&ring_mux);
   while (count < BLEPROXY_BATCH_MAX && ring_tail != ring_head)
      batch[count++] = ring[ring_tail++ & (BLEPROXY_RING_SIZE - 1)];
   taskEXIT_CRITICAL (&ring_mux);
   if (!count)
      return;

   pb_t resp = { payload, payload_cap, 0 };
   for (size_t i = 0; i < count; i++)
   {
      uint8_t item_buf[56];
      pb_t item = { item_buf, sizeof (item_buf), 0 };
      pb_u (&item, 1, batch[i].mac48);
      pb_s32 (&item, 2, batch[i].rssi);
      if (batch[i].addr_type)
         pb_u (&item, 3, batch[i].addr_type);
      pb_bytes (&item, 4, batch[i].data, batch[i].len);
      pb_bytes (&resp, 1, item.buf, item.len);
   }

   for (int i = 0; i < BLEPROXY_MAX_CLIENTS; i++)
      if (clients[i].fd >= 0 && clients[i].subscribed)
         if (send_msg (clients[i].fd, MSG_BLE_RAW_ADS_RESP, resp.buf, resp.len) < 0)
            client_close (&clients[i]);
}

static int
open_listener (void)
{
   int one = 1;
#ifdef CONFIG_LWIP_IPV6
   int s = socket (AF_INET6, SOCK_STREAM, IPPROTO_IP);
   if (s >= 0)
   {
      setsockopt (s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof (one));
#ifdef IPV6_V6ONLY
      int zero = 0;
      setsockopt (s, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof (zero));
#endif
      struct sockaddr_in6 a6 = { 0 };
      a6.sin6_family = AF_INET6;
      a6.sin6_port = htons (BLEPROXY_PORT);
      if (!bind (s, (struct sockaddr *) &a6, sizeof (a6)) && !listen (s, BLEPROXY_MAX_CLIENTS))
         return s;
      close (s);
   }
#endif
   int s4 = socket (AF_INET, SOCK_STREAM, IPPROTO_IP);
   if (s4 >= 0)
   {
      setsockopt (s4, SOL_SOCKET, SO_REUSEADDR, &one, sizeof (one));
      struct sockaddr_in a4 = { 0 };
      a4.sin_family = AF_INET;
      a4.sin_addr.s_addr = htonl (INADDR_ANY);
      a4.sin_port = htons (BLEPROXY_PORT);
      if (!bind (s4, (struct sockaddr *) &a4, sizeof (a4)) && !listen (s4, BLEPROXY_MAX_CLIENTS))
         return s4;
      close (s4);
   }
   return -1;
}

static void
register_mdns (void)
{
   char mac_hex[13];
   snprintf (mac_hex, sizeof (mac_hex), "%02x%02x%02x%02x%02x%02x",
             revk_mac[0], revk_mac[1], revk_mac[2], revk_mac[3], revk_mac[4], revk_mac[5]);
   const char *app = (revk_app && *revk_app) ? revk_app : "ESP32";
   const char *friendly = (instance && *instance) ? instance : ((hostname && *hostname) ? hostname : revk_id);
#ifdef CONFIG_REVK_ETHERNET
   const char *net = revk_has_eth () ? "ethernet" : "wifi";
#else
   const char *net = "wifi";
#endif
   mdns_txt_item_t txt[] = {
      {"mac", mac_hex},
      {"version", BLEPROXY_ESPHOME_VERSION},
      {"board", app},
      {"platform", "ESP32"},
      {"network", net},
      {"friendly_name", friendly},
   };
   mdns_service_add (NULL, "_esphomelib", "_tcp", BLEPROXY_PORT, txt, sizeof (txt) / sizeof (txt[0]));
}

static void
bleproxy_task (void *arg)
{
   (void) arg;
   size_t payload_cap = BLEPROXY_BATCH_MAX * 56;
   uint8_t *payload = mallocspi (payload_cap);
   client_t *clients = mallocspi (sizeof (client_t) * BLEPROXY_MAX_CLIENTS);
   if (!payload || !clients)
   {
      freez (payload);
      freez (clients);
      vTaskDelete (NULL);
      return;
   }
   for (int i = 0; i < BLEPROXY_MAX_CLIENTS; i++)
   {
      memset (&clients[i], 0, sizeof (clients[i]));
      clients[i].fd = -1;
   }

   while (revk_link_down ())
      vTaskDelay (pdMS_TO_TICKS (500));
   register_mdns ();

   int srv = -1;
   while ((srv = open_listener ()) < 0)
      vTaskDelay (pdMS_TO_TICKS (2000));
   ESP_LOGI (TAG, "BLE proxy listening on port %d", BLEPROXY_PORT);

   for (;;)
   {
      fd_set rfds;
      FD_ZERO (&rfds);
      FD_SET (srv, &rfds);
      int maxfd = srv;
      uint32_t now = uptime ();

      for (int i = 0; i < BLEPROXY_MAX_CLIENTS; i++)
      {
         if (clients[i].fd < 0)
            continue;
         if (now - clients[i].last_rx > BLEPROXY_IDLE_TIMEOUT)
         {
            client_close (&clients[i]);
            continue;
         }
         FD_SET (clients[i].fd, &rfds);
         if (clients[i].fd > maxfd)
            maxfd = clients[i].fd;
      }

      struct timeval tv = { 0, 100000 };
      if (select (maxfd + 1, &rfds, NULL, NULL, &tv) > 0)
      {
         if (FD_ISSET (srv, &rfds))
         {
            int cfd = accept (srv, NULL, NULL);
            if (cfd >= 0)
            {
               int one = 1;
               struct timeval snd_tv = { 2, 0 };
               setsockopt (cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof (one));
               setsockopt (cfd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof (one));
               setsockopt (cfd, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof (snd_tv));
               int slot = 0;
               for (int i = 0; i < BLEPROXY_MAX_CLIENTS; i++)
                  if (clients[i].fd < 0 || (clients[slot].fd >= 0 && clients[i].last_rx < clients[slot].last_rx))
                     slot = i;
               if (clients[slot].fd >= 0)
                  client_close (&clients[slot]);
               clients[slot].fd = cfd;
               clients[slot].last_rx = uptime ();
            }
         }
         for (int i = 0; i < BLEPROXY_MAX_CLIENTS; i++)
            if (clients[i].fd >= 0 && FD_ISSET (clients[i].fd, &rfds))
               client_recv (&clients[i]);
      }
      if (sub_count > 0)
         flush_ads (clients, payload, payload_cap);
   }
}

void
bleproxy_run (void)
{
   if (ring)
      return;
   ring = mallocspi (sizeof (*ring) * BLEPROXY_RING_SIZE);
   if (!ring)
      return;
   revk_task (TAG, bleproxy_task, NULL, 5);
}
#endif
