/*
 * Copyright (c) 2026, RISE Research Institutes of Sweden AB
 * All rights reserved.
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/**
 * \file
 *         Radio range test between two nodes.
 *
 *         The initiator broadcasts probes; any node that hears one answers
 *         immediately with a reply. Every packet carries the sender's own
 *         sequence number, the last sequence number it received from the
 *         peer and its receive statistics for the peer, so both nodes can
 *         tell whether the link works in one or both directions.
 *
 *         Statistics are kept per second. Once a second a node prints a
 *         report of the last seconds and updates its LED: off = nothing
 *         heard, two short blinks = one-way, and when bidirectional a short
 *         blink (under 50% delivery), on for half the second (under 90%)
 *         or on with a short off-blink (90% or more).
 */

#include "contiki.h"
#include "dev/leds.h"
#include "dev/radio.h"
#include "net/linkaddr.h"
#include "net/mac/mac.h"
#include "net/netstack.h"
#include "net/nullnet/nullnet.h"
#include "net/packetbuf.h"
#include "shell.h"
#include "shell-commands.h"
#if PLATFORM_HAS_BUTTON
#include "dev/button-hal.h"
#endif

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*---------------------------------------------------------------------------*/
#define RT_MAGIC0        'R'
#define RT_MAGIC1        'T'
#define RT_VERSION       1

#define RT_TYPE_PROBE    1
#define RT_TYPE_REPLY    2

#define RT_DEFAULT_INTERVAL_MS 1000
#define RT_DEFAULT_LEN         32
#define RT_MAX_LEN             100
#define RT_DEFAULT_SUMMARY_S   0
#define RT_DEFAULT_REPORT_S    1
/* Per-second statistics are kept for the last RT_BUCKETS seconds. */
#define RT_BUCKETS             10
/* The report and the LED keep printing this long after the peer was last
 * heard, so a lost link shows as 0% rather than as silence. */
#define RT_QUIET_MS            10000
#define RT_MIN_WINDOW_MS       5000
/* An ack_seq counts as fresh if it is one of our last few sequence numbers. */
#define RT_ACK_WINDOW          16

/* The LED shows an 8-step pattern per second, bit n for step n. */
#define RT_LED_STEPS           8
#define RT_LED_STEP            (CLOCK_SECOND / RT_LED_STEPS)
#define RT_LED_OFF             0x00
#define RT_LED_ONEWAY          0x05
#define RT_LED_POOR            0x01
#define RT_LED_FAIR            0x0f
#define RT_LED_GOOD            0x7f

#if LEDS_GREEN
#define RT_LED LEDS_GREEN
#elif LEDS_RED
#define RT_LED LEDS_RED
#else
#define RT_LED 1
#endif

typedef struct __attribute__((packed)) {
  uint8_t magic[2];
  uint8_t version;
  uint8_t type;
  uint8_t test_id;
  int8_t tx_power;      /* dBm of the sender */
  uint8_t channel;
  uint8_t flags;
  uint32_t seq;         /* sender's own sequence number */
  uint32_t ack_seq;     /* last sequence number received from the peer */
  uint32_t peer_rx;     /* packets the sender has received from the peer */
  uint32_t peer_lost;   /* packets the sender has missed from the peer */
  int8_t peer_rssi;     /* RSSI of the last packet received from the peer */
  uint8_t peer_lqi;
  uint16_t interval_10ms; /* probe interval (probes only) */
} rt_msg_t;

typedef enum { LINK_NONE, LINK_ONEWAY, LINK_BIDIR } link_state_t;
static const char *const link_names[] = { "NONE", "ONEWAY", "BIDIR" };

/* Configuration */
static struct {
  uint32_t interval_ms;
  uint32_t count;
  uint8_t len;
  uint8_t test_id;
  uint8_t verbose;
  bool csv;
  uint16_t summary_s;
  uint8_t report_s;
} cfg = {
  .interval_ms = RT_DEFAULT_INTERVAL_MS,
  .len = RT_DEFAULT_LEN,
  .verbose = 1,
  .summary_s = RT_DEFAULT_SUMMARY_S,
  .report_s = RT_DEFAULT_REPORT_S,
};

/* Statistics for one second. */
typedef struct {
  uint16_t tx;          /* packets sent */
  uint16_t rx;          /* packets received from the peer */
  uint16_t span;        /* peer sequence numbers covered: received + lost */
  uint16_t acked;       /* received packets acknowledging one of ours */
  uint16_t prx;         /* increase of the peer's received count for us */
  uint16_t pspan;       /* increase of the peer's received + lost count */
  uint16_t burst;       /* longest run of lost packets */
  uint16_t rtt_n;
  uint16_t prssi_n;
  int8_t rssi_min;
  int8_t rssi_max;
  int32_t rssi_sum;
  int32_t prssi_sum;    /* RSSI the peer reports for us */
  uint32_t lqi_sum;
  uint32_t rtt_sum_us;
} rt_bucket_t;

static rt_bucket_t buckets[RT_BUCKETS];
static uint8_t bucket_cur;     /* the bucket being filled */
static uint32_t seconds;       /* completed buckets */

/* Statistics about the peer, as seen by this node. */
static struct {
  bool locked;
  linkaddr_t addr;
  uint32_t first_seq;
  uint32_t last_seq;
  uint64_t history;     /* bit 0 = last_seq, bit n = last_seq - n */
  uint32_t rx;
  uint32_t lost;
  uint32_t dup;
  uint32_t burst;
  uint32_t max_burst;
  uint32_t restarts;
  uint32_t other_rx;
  int8_t rssi_last;
  int8_t rssi_min;
  int8_t rssi_max;
  int32_t rssi_sum;
  uint8_t lqi_last;
  clock_time_t last_rx_time;
  uint32_t window_ms;
  uint32_t interval_ms; /* the peer's probe interval */
  /* What the peer reports about us. */
  uint32_t last_ack;
  clock_time_t heard_me_time;
  bool heard_me;
  uint32_t peer_rx;
  uint32_t peer_lost;
  int8_t peer_rssi;
  uint8_t peer_lqi;
  int8_t peer_tx_power;
  uint8_t peer_channel;
} peer;

/* Our own transmissions. */
static struct {
  bool running;         /* initiator: sending probes */
  uint32_t remaining;
  uint32_t seq;
  uint32_t probes;
  uint32_t replies;
  uint32_t answered;    /* probes that got a reply */
  uint32_t rtt_last_us;
  uint32_t rtt_min_us;
  uint32_t rtt_max_us;
  uint64_t rtt_sum_us;
  uint32_t tx_ok;
  uint32_t tx_busy;
  uint32_t tx_err;
} me;

static link_state_t link_state;
static uint8_t led_pattern;
static uint8_t led_step;
static struct ctimer led_timer;
static struct etimer probe_timer;
static struct etimer summary_timer;
static uint8_t tx_buf[RT_MAX_LEN];

/* Recent probes waiting for a reply: at high rates a reply often arrives
 * after the next probe has been sent. seq 0 marks a free slot. */
#define RT_PROBE_SLOTS 16
static struct {
  uint32_t seq;
  rtimer_clock_t time;
} probe_slots[RT_PROBE_SLOTS];

/* Reply requested from the input callback, sent from the process. */
static bool reply_pending;

PROCESS(radio_range_test_process, "Radio range test");
AUTOSTART_PROCESSES(&radio_range_test_process);
/*---------------------------------------------------------------------------*/
static uint32_t
permille(uint32_t part, uint32_t total)
{
  return total == 0 ? 0 : (uint32_t)(((uint64_t)part * 1000) / total);
}
/*---------------------------------------------------------------------------*/
static uint32_t
now_ms(void)
{
  return (uint32_t)(((uint64_t)clock_time() * 1000) / CLOCK_SECOND);
}
/*---------------------------------------------------------------------------*/
static int
popcount64(uint64_t v)
{
  int n = 0;
  while(v) {
    v &= v - 1;
    n++;
  }
  return n;
}
/*---------------------------------------------------------------------------*/
/* Delivery ratio over the last 64 sequence numbers, in permille. */
static uint32_t
recent_permille(void)
{
  uint32_t span;
  if(peer.rx == 0) {
    return 0;
  }
  span = peer.last_seq - peer.first_seq + 1;
  if(span > 64) {
    span = 64;
  }
  return permille(popcount64(span == 64 ? peer.history
                             : peer.history & ((1ULL << span) - 1)), span);
}
/*---------------------------------------------------------------------------*/
static radio_value_t
get_radio(radio_param_t param)
{
  radio_value_t v = 0;
  NETSTACK_RADIO.get_value(param, &v);
  return v;
}
/*---------------------------------------------------------------------------*/
static void
print_addr(const linkaddr_t *addr)
{
  for(int i = 0; i < LINKADDR_SIZE; i++) {
    printf("%s%02x", i ? ":" : "", addr->u8[i]);
  }
}
/*---------------------------------------------------------------------------*/
static void
reset_peer(void)
{
  memset(&peer, 0, sizeof(peer));
  peer.window_ms = RT_MIN_WINDOW_MS;
}
/*---------------------------------------------------------------------------*/
static void
reset_stats(void)
{
  bool running = me.running;
  uint32_t remaining = me.remaining;
  uint32_t seq = me.seq;

  reset_peer();
  memset(&me, 0, sizeof(me));
  memset(buckets, 0, sizeof(buckets));
  memset(probe_slots, 0, sizeof(probe_slots));
  /* Keep our sequence numbers going so the peer does not see a restart. */
  me.seq = seq;
  me.running = running;
  me.remaining = remaining;
}
/*---------------------------------------------------------------------------*/
/* LED and link state                                                        */
/*---------------------------------------------------------------------------*/
static link_state_t
compute_link_state(void)
{
  clock_time_t window = (clock_time_t)
    (((uint64_t)peer.window_ms * CLOCK_SECOND) / 1000);
  clock_time_t now = clock_time();

  if(peer.rx == 0 || now - peer.last_rx_time > window) {
    return LINK_NONE;
  }
  if(peer.heard_me && now - peer.heard_me_time <= window) {
    return LINK_BIDIR;
  }
  return LINK_ONEWAY;
}
/*---------------------------------------------------------------------------*/
static void
update_link_state(void)
{
  link_state_t state = compute_link_state();

  if(state != link_state) {
    printf("link %s -> %s\n", link_names[link_state], link_names[state]);
    link_state = state;
    if(state == LINK_NONE) {
      led_pattern = RT_LED_OFF;
    }
  }
}
/*---------------------------------------------------------------------------*/
/* Per-second statistics                                                     */
/*---------------------------------------------------------------------------*/
static rt_bucket_t *
cur_bucket(void)
{
  return &buckets[bucket_cur];
}
/*---------------------------------------------------------------------------*/
/* Sum of the last n completed seconds. */
static void
window_sum(rt_bucket_t *w, unsigned n)
{
  memset(w, 0, sizeof(*w));
  if(n > seconds) {
    n = seconds;
  }
  if(n > RT_BUCKETS - 1) {
    n = RT_BUCKETS - 1;
  }
  for(unsigned i = 1; i <= n; i++) {
    const rt_bucket_t *b = &buckets[(bucket_cur + RT_BUCKETS - i) % RT_BUCKETS];
    if(b->rx > 0) {
      if(w->rx == 0 || b->rssi_min < w->rssi_min) {
        w->rssi_min = b->rssi_min;
      }
      if(w->rx == 0 || b->rssi_max > w->rssi_max) {
        w->rssi_max = b->rssi_max;
      }
    }
    w->tx += b->tx;
    w->rx += b->rx;
    w->span += b->span;
    w->acked += b->acked;
    w->prx += b->prx;
    w->pspan += b->pspan;
    if(b->burst > w->burst) {
      w->burst = b->burst;
    }
    w->rtt_n += b->rtt_n;
    w->prssi_n += b->prssi_n;
    w->rssi_sum += b->rssi_sum;
    w->prssi_sum += b->prssi_sum;
    w->lqi_sum += b->lqi_sum;
    w->rtt_sum_us += b->rtt_sum_us;
  }
}
/*---------------------------------------------------------------------------*/
/* Delivery in permille, or -1 if unknown. Late packets can make rx exceed
 * span. */
static int
down_permille(const rt_bucket_t *w)
{
  if(w->span == 0) {
    return w->rx == 0 ? 0 : 1000;
  }
  return w->rx >= w->span ? 1000 : (int)permille(w->rx, w->span);
}
/*---------------------------------------------------------------------------*/
static int
up_permille(const rt_bucket_t *w)
{
  if(w->pspan == 0) {
    return w->rx == 0 ? 0 : -1;
  }
  return w->prx >= w->pspan ? 1000 : (int)permille(w->prx, w->pspan);
}
/*---------------------------------------------------------------------------*/
static uint32_t
probe_interval_ms(void)
{
  if(me.running) {
    return cfg.interval_ms;
  }
  return peer.interval_ms ? peer.interval_ms : RT_DEFAULT_INTERVAL_MS;
}
/*---------------------------------------------------------------------------*/
/* Seconds that hold at least two probe intervals, to smooth over packets
 * that fall on either side of a second boundary. */
static unsigned
short_window(unsigned min)
{
  unsigned n = (unsigned)((2 * probe_interval_ms() + 999) / 1000);
  if(n < min) {
    n = min;
  }
  return n < RT_BUCKETS - 1 ? n : RT_BUCKETS - 1;
}
/*---------------------------------------------------------------------------*/
static bool
recently_heard(void)
{
  return peer.rx > 0 &&
    clock_time() - peer.last_rx_time <
    (clock_time_t)((RT_QUIET_MS * (uint64_t)CLOCK_SECOND) / 1000);
}
/*---------------------------------------------------------------------------*/
static uint8_t
compute_led_pattern(void)
{
  rt_bucket_t w;
  int down, up, q;

  window_sum(&w, short_window(1));
  if(w.rx == 0) {
    return RT_LED_OFF;
  }
  if(w.acked == 0) {
    return RT_LED_ONEWAY;
  }
  down = down_permille(&w);
  up = up_permille(&w);
  q = up >= 0 && up < down ? up : down;
  if(q < 500) {
    return RT_LED_POOR;
  }
  return q < 900 ? RT_LED_FAIR : RT_LED_GOOD;
}
/*---------------------------------------------------------------------------*/
static void
print_pm(int pm)
{
  if(pm < 0) {
    printf("-");
  } else {
    printf("%d%%", (pm + 5) / 10);
  }
}
/*---------------------------------------------------------------------------*/
static int
rounded_div(int32_t a, int32_t b)
{
  return (int)(a >= 0 ? (a + b / 2) / b : (a - b / 2) / b);
}
/*---------------------------------------------------------------------------*/
/* One-line report: the last few seconds, then the last 10 seconds. */
static void
print_report(void)
{
  rt_bucket_t w, l;
  unsigned n = short_window(cfg.report_s);
  uint32_t ms = now_ms();

  window_sum(&w, n);
  window_sum(&l, RT_BUCKETS - 1);

  if(cfg.csv) {
    printf("RS,%" PRIu32 ",%u,%u,%u,%u,%u,%u,", ms, n, w.tx, w.rx, w.span,
           w.prx, w.pspan);
    if(w.rx > 0) {
      printf("%d,%d,%d,%u,", w.rssi_min, rounded_div(w.rssi_sum, w.rx),
             w.rssi_max, (unsigned)((w.lqi_sum + w.rx / 2) / w.rx));
    } else {
      printf(",,,,");
    }
    if(w.prssi_n > 0) {
      printf("%d", rounded_div(w.prssi_sum, w.prssi_n));
    }
    printf(",%u,", w.burst);
    if(w.rtt_n > 0) {
      printf("%" PRIu32, w.rtt_sum_us / w.rtt_n / 1000);
    }
    printf(",%u,%u,%u,%u,%s\n", l.rx, l.span, l.prx, l.pspan,
           link_names[link_state]);
  }
  if(cfg.verbose < 1) {
    return;
  }

  printf("[%" PRIu32 ".%" PRIu32 "s %us] tx %u | down %u/%u ",
         ms / 1000, (ms % 1000) / 100, n, w.tx, w.rx, w.span);
  print_pm(down_permille(&w));
  if(w.rx > 0) {
    printf(" rssi %d/%d/%d lqi %u", w.rssi_min,
           rounded_div(w.rssi_sum, w.rx), w.rssi_max,
           (unsigned)((w.lqi_sum + w.rx / 2) / w.rx));
  } else {
    printf(" rssi - lqi -");
  }
  printf(" | up %u/%u ", w.prx, w.pspan);
  print_pm(up_permille(&w));
  if(w.prssi_n > 0) {
    printf(" rssi %d", rounded_div(w.prssi_sum, w.prssi_n));
  } else {
    printf(" rssi -");
  }
  printf(" | burst %u | rtt ", w.burst);
  if(w.rtt_n > 0) {
    printf("%" PRIu32 "ms", w.rtt_sum_us / w.rtt_n / 1000);
  } else {
    printf("-");
  }
  printf(" | 10s down ");
  print_pm(down_permille(&l));
  printf(" up ");
  print_pm(up_permille(&l));
  printf(" | %s\n", link_names[link_state]);
}
/*---------------------------------------------------------------------------*/
static void
next_second(void)
{
  seconds++;
  bucket_cur = (bucket_cur + 1) % RT_BUCKETS;
  memset(cur_bucket(), 0, sizeof(rt_bucket_t));

  update_link_state();
  led_pattern = compute_led_pattern();
  if(cfg.report_s > 0 && seconds % cfg.report_s == 0 &&
     (me.running || recently_heard())) {
    print_report();
  }
}
/*---------------------------------------------------------------------------*/
static void
led_tick(void *ptr)
{
  ctimer_reset(&led_timer);
  if(led_pattern & (1 << led_step)) {
    leds_on(RT_LED);
  } else {
    leds_off(RT_LED);
  }
  if(++led_step == RT_LED_STEPS) {
    led_step = 0;
    next_second();
  }
}
/*---------------------------------------------------------------------------*/
/* Transmission                                                              */
/*---------------------------------------------------------------------------*/
static void
tx_done(void *ptr, int status, int transmissions)
{
  switch(status) {
  case MAC_TX_OK:
    me.tx_ok++;
    break;
  case MAC_TX_COLLISION:
    me.tx_busy++;
    break;
  default:
    me.tx_err++;
    break;
  }
  if(status != MAC_TX_OK && cfg.verbose >= 2) {
    printf("tx #%" PRIu32 " failed: %s\n", me.seq,
           status == MAC_TX_COLLISION ? "channel busy" : "error");
  }
}
/*---------------------------------------------------------------------------*/
static void
send_msg(uint8_t type)
{
  rt_msg_t msg;
  uint32_t interval = cfg.interval_ms / 10;

  memset(&msg, 0, sizeof(msg));
  msg.magic[0] = RT_MAGIC0;
  msg.magic[1] = RT_MAGIC1;
  msg.version = RT_VERSION;
  msg.type = type;
  msg.test_id = cfg.test_id;
  msg.tx_power = (int8_t)get_radio(RADIO_PARAM_TXPOWER);
  msg.channel = (uint8_t)get_radio(RADIO_PARAM_CHANNEL);
  msg.seq = ++me.seq;
  msg.ack_seq = peer.last_seq;
  msg.peer_rx = peer.rx;
  msg.peer_lost = peer.lost;
  msg.peer_rssi = peer.rssi_last;
  msg.peer_lqi = peer.lqi_last;
  msg.interval_10ms = interval > UINT16_MAX ? UINT16_MAX : (uint16_t)interval;

  memcpy(tx_buf, &msg, sizeof(msg));
  for(int i = sizeof(msg); i < cfg.len; i++) {
    tx_buf[i] = (uint8_t)i;
  }

  cur_bucket()->tx++;
  if(type == RT_TYPE_PROBE) {
    me.probes++;
    probe_slots[msg.seq % RT_PROBE_SLOTS].seq = msg.seq;
    probe_slots[msg.seq % RT_PROBE_SLOTS].time = RTIMER_NOW();
  } else {
    me.replies++;
  }

  if(cfg.verbose >= 3) {
    printf("tx %s #%" PRIu32 " ack %" PRIu32 "\n",
           type == RT_TYPE_PROBE ? "probe" : "reply", msg.seq, msg.ack_seq);
  }

  /* Like nullnet's output(), but with a callback for the MAC status. */
  packetbuf_clear();
  packetbuf_copyfrom(tx_buf, cfg.len);
  packetbuf_set_addr(PACKETBUF_ADDR_RECEIVER, &linkaddr_null);
  packetbuf_set_addr(PACKETBUF_ADDR_SENDER, &linkaddr_node_addr);
  NETSTACK_MAC.send(tx_done, NULL);
}
/*---------------------------------------------------------------------------*/
/* Reception                                                                 */
/*---------------------------------------------------------------------------*/
/* Returns how many new peer sequence numbers the packet covers (received
 * plus newly lost ones), 0 for a late packet, -1 for a duplicate. */
static int32_t
record_rx_seq(uint32_t seq)
{
  uint32_t gap = 0;

  if(peer.rx > 0 && seq <= peer.last_seq) {
    uint32_t back = peer.last_seq - seq;
    if(back < 64) {
      if(peer.history & (1ULL << back)) {
        peer.dup++;
        return -1;
      }
      /* Late packet that was counted as lost. */
      peer.history |= 1ULL << back;
      peer.rx++;
      if(peer.lost > 0) {
        peer.lost--;
      }
      return 0;
    }
    /* Sequence number went far back: the peer has restarted. */
    printf("peer restarted (seq %" PRIu32 " after %" PRIu32 ")\n",
           seq, peer.last_seq);
    peer.restarts++;
    peer.rx = 0;
    peer.lost = 0;
    peer.burst = 0;
  }

  if(peer.rx == 0) {
    peer.first_seq = seq;
    peer.history = 1;
  } else {
    gap = seq - peer.last_seq - 1;
    peer.lost += gap;
    if(gap > 0) {
      peer.burst = gap;
      if(peer.burst > peer.max_burst) {
        peer.max_burst = peer.burst;
      }
    }
    peer.history = gap >= 63 ? 1 : (peer.history << (gap + 1)) | 1;
  }
  peer.last_seq = seq;
  peer.rx++;
  if(gap > cur_bucket()->burst) {
    cur_bucket()->burst = gap > UINT16_MAX ? UINT16_MAX : (uint16_t)gap;
  }
  return gap >= INT32_MAX ? INT32_MAX : (int32_t)gap + 1;
}
/*---------------------------------------------------------------------------*/
static void
print_rx_line(const rt_msg_t *msg, int8_t rssi, uint8_t lqi, bool rtt_valid)
{
  uint32_t down = permille(peer.rx, peer.rx + peer.lost);
  uint32_t up = permille(peer.peer_rx, peer.peer_rx + peer.peer_lost);

  if(cfg.csv) {
    printf("RT,%" PRIu32 ",%s,%" PRIu32 ",%" PRIu32 ",%d,%u,%d,%u,"
           "%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32
           ",%s\n",
           now_ms(), msg->type == RT_TYPE_PROBE ? "probe" : "reply",
           msg->seq, msg->ack_seq, rssi, lqi, peer.peer_rssi, peer.peer_lqi,
           peer.rx, peer.lost, peer.peer_rx, peer.peer_lost,
           rtt_valid ? me.rtt_last_us : 0, link_names[link_state]);
  }
  if(cfg.verbose >= 2) {
    printf("rx %s #%" PRIu32 " ack %" PRIu32 " rssi %d lqi %u",
           msg->type == RT_TYPE_PROBE ? "probe" : "reply",
           msg->seq, msg->ack_seq, rssi, lqi);
    if(rtt_valid) {
      printf(" rtt %" PRIu32 ".%01" PRIu32 "ms",
             me.rtt_last_us / 1000, (me.rtt_last_us % 1000) / 100);
    }
    if(peer.peer_rx > 0) {
      printf(" | peer hears me rssi %d", peer.peer_rssi);
    } else {
      printf(" | peer hears me rssi -");
    }
    printf(" | down %" PRIu32 ".%" PRIu32 "%% up %" PRIu32 ".%" PRIu32
           "%% | %s\n", down / 10, down % 10, up / 10, up % 10,
           link_names[link_state]);
  }
}
/*---------------------------------------------------------------------------*/
static void
input_callback(const void *data, uint16_t len,
               const linkaddr_t *src, const linkaddr_t *dest)
{
  rt_msg_t msg;
  int8_t rssi;
  uint8_t lqi;
  bool rtt_valid = false;
  bool reply = true;
  uint32_t window;
  int32_t span;
  rt_bucket_t *b = cur_bucket();

  if(len < sizeof(msg)) {
    return;
  }
  memcpy(&msg, data, sizeof(msg));
  if(msg.magic[0] != RT_MAGIC0 || msg.magic[1] != RT_MAGIC1 ||
     msg.version != RT_VERSION || msg.test_id != cfg.test_id ||
     (msg.type != RT_TYPE_PROBE && msg.type != RT_TYPE_REPLY)) {
    return;
  }

  rssi = (int8_t)packetbuf_attr(PACKETBUF_ATTR_RSSI);
  lqi = (uint8_t)packetbuf_attr(PACKETBUF_ATTR_LINK_QUALITY);

  if(!peer.locked) {
    peer.locked = true;
    linkaddr_copy(&peer.addr, src);
    printf("peer ");
    print_addr(src);
    printf("\n");
  } else if(!linkaddr_cmp(&peer.addr, src)) {
    if(peer.other_rx++ == 0) {
      printf("ignoring packets from ");
      print_addr(src);
      printf(" ('rt reset' to change peer)\n");
    }
    return;
  }

  if(msg.type == RT_TYPE_PROBE && me.running) {
    /* Both nodes are initiators: the one with the lower address yields.
     * The other one still counts the probe, but does not answer it. */
    if(memcmp(&linkaddr_node_addr, src, LINKADDR_SIZE) < 0) {
      me.running = false;
      printf("yielding to ");
      print_addr(src);
      printf(", now responder\n");
    } else {
      reply = false;
    }
  }

  span = record_rx_seq(msg.seq);
  if(span < 0) {
    return;
  }
  b->span += span > UINT16_MAX ? UINT16_MAX : (uint16_t)span;
  if(b->rx == 0 || rssi < b->rssi_min) {
    b->rssi_min = rssi;
  }
  if(b->rx == 0 || rssi > b->rssi_max) {
    b->rssi_max = rssi;
  }
  b->rx++;
  b->rssi_sum += rssi;
  b->lqi_sum += lqi;
  peer.last_rx_time = clock_time();
  peer.rssi_last = rssi;
  peer.lqi_last = lqi;
  if(peer.rx == 1 || rssi < peer.rssi_min) {
    peer.rssi_min = rssi;
  }
  if(peer.rx == 1 || rssi > peer.rssi_max) {
    peer.rssi_max = rssi;
  }
  peer.rssi_sum += rssi;

  /* What the peer knows about us. */
  if(msg.ack_seq != 0 && msg.ack_seq != peer.last_ack &&
     msg.ack_seq <= me.seq && me.seq - msg.ack_seq < RT_ACK_WINDOW) {
    peer.heard_me = true;
    peer.heard_me_time = clock_time();
    b->acked++;
  }
  /* What the peer has received from us since its previous packet; skipped
   * for the first packet and when the peer's counters went back. */
  if(peer.rx > 1 && msg.peer_rx >= peer.peer_rx &&
     msg.peer_rx + msg.peer_lost >= peer.peer_rx + peer.peer_lost) {
    b->prx += (uint16_t)(msg.peer_rx - peer.peer_rx);
    b->pspan += (uint16_t)(msg.peer_rx + msg.peer_lost -
                           peer.peer_rx - peer.peer_lost);
  }
  if(msg.peer_rx > 0) {
    b->prssi_sum += msg.peer_rssi;
    b->prssi_n++;
  }
  peer.last_ack = msg.ack_seq;
  peer.peer_rx = msg.peer_rx;
  peer.peer_lost = msg.peer_lost;
  peer.peer_rssi = msg.peer_rssi;
  peer.peer_lqi = msg.peer_lqi;
  peer.peer_tx_power = msg.tx_power;
  peer.peer_channel = msg.channel;

  if(msg.type == RT_TYPE_PROBE) {
    window = 3 * (uint32_t)msg.interval_10ms * 10;
    peer.window_ms = window > RT_MIN_WINDOW_MS ? window : RT_MIN_WINDOW_MS;
    peer.interval_ms = (uint32_t)msg.interval_10ms * 10;
    if(reply) {
      reply_pending = true;
      process_poll(&radio_range_test_process);
    }
  } else if(msg.ack_seq != 0 &&
            probe_slots[msg.ack_seq % RT_PROBE_SLOTS].seq == msg.ack_seq) {
    rtimer_clock_t ticks = RTIMER_NOW() -
      probe_slots[msg.ack_seq % RT_PROBE_SLOTS].time;
    probe_slots[msg.ack_seq % RT_PROBE_SLOTS].seq = 0;
    me.answered++;
    me.rtt_last_us = (uint32_t)(((uint64_t)ticks * 1000000) / RTIMER_SECOND);
    if(me.rtt_min_us == 0 || me.rtt_last_us < me.rtt_min_us) {
      me.rtt_min_us = me.rtt_last_us;
    }
    if(me.rtt_last_us > me.rtt_max_us) {
      me.rtt_max_us = me.rtt_last_us;
    }
    me.rtt_sum_us += me.rtt_last_us;
    b->rtt_sum_us += me.rtt_last_us;
    b->rtt_n++;
    rtt_valid = true;
  }

  update_link_state();
  print_rx_line(&msg, rssi, lqi, rtt_valid);
}
/*---------------------------------------------------------------------------*/
/* Output                                                                    */
/*---------------------------------------------------------------------------*/
static void
print_pct(uint32_t pm)
{
  printf("%" PRIu32 ".%" PRIu32 "%%", pm / 10, pm % 10);
}
/*---------------------------------------------------------------------------*/
static void
print_summary(void)
{
  int32_t avg10 = peer.rx ? (peer.rssi_sum * 10) / (int32_t)peer.rx : 0;

  printf("--- t=%" PRIu32 "s ch %d tx %d dBm len %u %s link %s peer ",
         now_ms() / 1000, (int)get_radio(RADIO_PARAM_CHANNEL),
         (int)get_radio(RADIO_PARAM_TXPOWER), cfg.len,
         me.running ? "initiator" : "responder", link_names[link_state]);
  if(peer.locked) {
    print_addr(&peer.addr);
  } else {
    printf("none");
  }
  printf("\n");

  if(peer.rx > 0) {
    printf("    I hear peer: %" PRIu32 "/%" PRIu32 " ",
           peer.rx, peer.rx + peer.lost);
    print_pct(permille(peer.rx, peer.rx + peer.lost));
    printf(" (last 64: ");
    print_pct(recent_permille());
    printf(") dup %" PRIu32 " max loss burst %" PRIu32
           " | rssi last %d avg %s%ld.%ld min %d max %d lqi %u"
           " | last heard %" PRIu32 "s ago\n",
           peer.dup, peer.max_burst, peer.rssi_last, avg10 < 0 ? "-" : "",
           labs((long)avg10) / 10, labs((long)avg10) % 10,
           peer.rssi_min, peer.rssi_max, peer.lqi_last,
           (uint32_t)((clock_time() - peer.last_rx_time) / CLOCK_SECOND));
    printf("    peer hears me: %" PRIu32 "/%" PRIu32 " ",
           peer.peer_rx, peer.peer_rx + peer.peer_lost);
    print_pct(permille(peer.peer_rx, peer.peer_rx + peer.peer_lost));
    printf(" rssi %d lqi %u | peer ch %u tx %d dBm\n",
           peer.peer_rssi, peer.peer_lqi, peer.peer_channel,
           peer.peer_tx_power);
    if(peer.peer_channel != (uint8_t)get_radio(RADIO_PARAM_CHANNEL)) {
      printf("    warning: peer reports a different channel\n");
    }
  }
  if(me.probes > 0) {
    printf("    probes %" PRIu32 " answered %" PRIu32 " ",
           me.probes, me.answered);
    print_pct(permille(me.answered, me.probes));
    if(me.answered > 0) {
      printf(" rtt avg %" PRIu32 " min %" PRIu32 " max %" PRIu32 " us",
             (uint32_t)(me.rtt_sum_us / me.answered),
             me.rtt_min_us, me.rtt_max_us);
    }
    printf("\n");
  }
  printf("    tx probes %" PRIu32 " replies %" PRIu32 " | mac ok %" PRIu32
         " busy %" PRIu32 " err %" PRIu32,
         me.probes, me.replies, me.tx_ok, me.tx_busy, me.tx_err);
  if(peer.other_rx > 0) {
    printf(" | ignored %" PRIu32 " from others", peer.other_rx);
  }
  if(peer.restarts > 0) {
    printf(" | peer restarts %" PRIu32, peer.restarts);
  }
  printf("\n");
}
/*---------------------------------------------------------------------------*/
static void
start_test(void)
{
  me.running = true;
  me.remaining = cfg.count;
  printf("test started: interval %" PRIu32 " ms", cfg.interval_ms);
  if(cfg.count) {
    printf(", %" PRIu32 " probes", cfg.count);
  }
  printf("\n");
  process_post(&radio_range_test_process, PROCESS_EVENT_CONTINUE, NULL);
}
/*---------------------------------------------------------------------------*/
static void
stop_test(void)
{
  if(me.running) {
    me.running = false;
    printf("test stopped\n");
    print_summary();
  }
}
/*---------------------------------------------------------------------------*/
/* Shell                                                                     */
/*---------------------------------------------------------------------------*/
static bool
parse_long(const char *str, long min, long max, long *value)
{
  char *end;
  long v;

  if(str == NULL) {
    return false;
  }
  v = strtol(str, &end, 0);
  if(end == str || *end != '\0' || v < min || v > max) {
    return false;
  }
  *value = v;
  return true;
}
/*---------------------------------------------------------------------------*/
static void
print_settings(shell_output_func output)
{
  SHELL_OUTPUT(output, "node ");
  shell_output_lladdr(output, &linkaddr_node_addr);
  SHELL_OUTPUT(output,
               " %s | ch %d tx %d dBm (%d..%d) | interval %lu ms count %lu"
               " len %u id %u | verbose %u csv %s report %u s summary %u s\n",
               me.running ? "initiator" : "responder",
               (int)get_radio(RADIO_PARAM_CHANNEL),
               (int)get_radio(RADIO_PARAM_TXPOWER),
               (int)get_radio(RADIO_CONST_TXPOWER_MIN),
               (int)get_radio(RADIO_CONST_TXPOWER_MAX),
               (unsigned long)cfg.interval_ms, (unsigned long)cfg.count,
               cfg.len, cfg.test_id, cfg.verbose, cfg.csv ? "on" : "off",
               cfg.report_s, cfg.summary_s);
}
/*---------------------------------------------------------------------------*/
static void
print_usage(shell_output_func output)
{
  SHELL_OUTPUT(output,
               "rt start [interval_ms [count]] | stop | stats | reset | "
               "status\n");
  SHELL_OUTPUT(output,
               "rt channel [11-26] | txpower [dBm|max] | rate [per s] | "
               "interval [ms] | len [bytes] | id [n]\n");
  SHELL_OUTPUT(output,
               "rt verbose [0-3] | csv [on|off] | report [s, 0=off] | "
               "summary [s, 0=off] | mark [text]\n");
}
/*---------------------------------------------------------------------------*/
static PT_THREAD(cmd_rt(struct pt *pt, shell_output_func output, char *args))
{
  char *next_args;
  char *cmd;
  long v;

  PT_BEGIN(pt);

  SHELL_ARGS_INIT(args, next_args);
  SHELL_ARGS_NEXT(args, next_args);
  cmd = args;
  SHELL_ARGS_NEXT(args, next_args);

  if(cmd == NULL || !strcmp(cmd, "status")) {
    print_settings(output);
  } else if(!strcmp(cmd, "help")) {
    print_usage(output);
  } else if(!strcmp(cmd, "start")) {
    cfg.count = 0;
    if(args != NULL) {
      if(!parse_long(args, 10, 3600000, &v)) {
        SHELL_OUTPUT(output, "interval must be 10..3600000 ms\n");
        PT_EXIT(pt);
      }
      cfg.interval_ms = (uint32_t)v;
      SHELL_ARGS_NEXT(args, next_args);
      if(args != NULL) {
        if(!parse_long(args, 0, 100000000, &v)) {
          SHELL_OUTPUT(output, "bad count\n");
          PT_EXIT(pt);
        }
        cfg.count = (uint32_t)v;
      }
    }
    start_test();
  } else if(!strcmp(cmd, "stop")) {
    stop_test();
  } else if(!strcmp(cmd, "stats")) {
    print_summary();
  } else if(!strcmp(cmd, "reset")) {
    reset_stats();
    update_link_state();
    SHELL_OUTPUT(output, "statistics and peer reset\n");
  } else if(!strcmp(cmd, "channel")) {
    if(args != NULL) {
      if(!parse_long(args, 0, 255, &v) ||
         NETSTACK_RADIO.set_value(RADIO_PARAM_CHANNEL, v)
         != RADIO_RESULT_OK) {
        SHELL_OUTPUT(output, "failed to set channel\n");
        PT_EXIT(pt);
      }
      SHELL_OUTPUT(output, "note: the peer must use the same channel\n");
    }
    SHELL_OUTPUT(output, "channel %d\n", (int)get_radio(RADIO_PARAM_CHANNEL));
  } else if(!strcmp(cmd, "txpower")) {
    if(args != NULL) {
      if(!strcmp(args, "max")) {
        v = get_radio(RADIO_CONST_TXPOWER_MAX);
      } else if(!parse_long(args, -128, 127, &v)) {
        SHELL_OUTPUT(output, "bad tx power\n");
        PT_EXIT(pt);
      }
      if(NETSTACK_RADIO.set_value(RADIO_PARAM_TXPOWER, v)
         != RADIO_RESULT_OK) {
        SHELL_OUTPUT(output, "failed to set tx power %ld dBm\n", v);
        PT_EXIT(pt);
      }
    }
    SHELL_OUTPUT(output, "tx power %d dBm\n",
                 (int)get_radio(RADIO_PARAM_TXPOWER));
  } else if(!strcmp(cmd, "rate")) {
    if(args != NULL) {
      if(!parse_long(args, 1, 100, &v)) {
        SHELL_OUTPUT(output, "rate must be 1..100 probes/s\n");
        PT_EXIT(pt);
      }
      cfg.interval_ms = (uint32_t)(1000 / v);
      if(me.running) {
        process_post(&radio_range_test_process, PROCESS_EVENT_CONTINUE, NULL);
      }
    }
    SHELL_OUTPUT(output, "interval %lu ms\n", (unsigned long)cfg.interval_ms);
  } else if(!strcmp(cmd, "report")) {
    if(args != NULL) {
      if(!parse_long(args, 0, RT_BUCKETS - 1, &v)) {
        SHELL_OUTPUT(output, "report must be 0..%u s\n", RT_BUCKETS - 1);
        PT_EXIT(pt);
      }
      cfg.report_s = (uint8_t)v;
    }
    SHELL_OUTPUT(output, "report every %u s\n", cfg.report_s);
  } else if(!strcmp(cmd, "mark")) {
    /* The rest of the line, as typed. */
    printf("mark %" PRIu32 " %s%s%s\n", now_ms(), args ? args : "",
           next_args ? " " : "", next_args ? next_args : "");
  } else if(!strcmp(cmd, "interval")) {
    if(args != NULL) {
      if(!parse_long(args, 10, 3600000, &v)) {
        SHELL_OUTPUT(output, "interval must be 10..3600000 ms\n");
        PT_EXIT(pt);
      }
      cfg.interval_ms = (uint32_t)v;
      if(me.running) {
        process_post(&radio_range_test_process, PROCESS_EVENT_CONTINUE, NULL);
      }
    }
    SHELL_OUTPUT(output, "interval %lu ms\n", (unsigned long)cfg.interval_ms);
  } else if(!strcmp(cmd, "len")) {
    if(args != NULL) {
      if(!parse_long(args, sizeof(rt_msg_t), RT_MAX_LEN, &v)) {
        SHELL_OUTPUT(output, "len must be %u..%u\n",
                     (unsigned)sizeof(rt_msg_t), RT_MAX_LEN);
        PT_EXIT(pt);
      }
      cfg.len = (uint8_t)v;
    }
    SHELL_OUTPUT(output, "len %u\n", cfg.len);
  } else if(!strcmp(cmd, "id")) {
    if(args != NULL) {
      if(!parse_long(args, 0, 255, &v)) {
        SHELL_OUTPUT(output, "id must be 0..255\n");
        PT_EXIT(pt);
      }
      cfg.test_id = (uint8_t)v;
    }
    SHELL_OUTPUT(output, "id %u\n", cfg.test_id);
  } else if(!strcmp(cmd, "verbose")) {
    if(args != NULL) {
      if(!parse_long(args, 0, 3, &v)) {
        SHELL_OUTPUT(output, "verbose must be 0..3\n");
        PT_EXIT(pt);
      }
      cfg.verbose = (uint8_t)v;
    }
    SHELL_OUTPUT(output, "verbose %u\n", cfg.verbose);
  } else if(!strcmp(cmd, "csv")) {
    if(args != NULL) {
      cfg.csv = !strcmp(args, "on") || !strcmp(args, "1");
    }
    SHELL_OUTPUT(output, "csv %s\n", cfg.csv ? "on" : "off");
    if(cfg.csv) {
      SHELL_OUTPUT(output, "RT,ms,type,seq,ack,rssi,lqi,peer_rssi,peer_lqi,"
                   "rx,lost,peer_rx,peer_lost,rtt_us,link\n");
      SHELL_OUTPUT(output, "RS,ms,window_s,tx,rx,span,peer_rx,peer_span,"
                   "rssi_min,rssi_avg,rssi_max,lqi_avg,peer_rssi,burst,"
                   "rtt_ms,rx_10s,span_10s,peer_rx_10s,peer_span_10s,link\n");
    }
  } else if(!strcmp(cmd, "summary")) {
    if(args != NULL) {
      if(!parse_long(args, 0, 3600, &v)) {
        SHELL_OUTPUT(output, "summary must be 0..3600 s\n");
        PT_EXIT(pt);
      }
      cfg.summary_s = (uint16_t)v;
      process_post(&radio_range_test_process, PROCESS_EVENT_CONTINUE, NULL);
    }
    SHELL_OUTPUT(output, "summary every %u s\n", cfg.summary_s);
  } else {
    print_usage(output);
  }

  PT_END(pt);
}
/*---------------------------------------------------------------------------*/
static const struct shell_command_t rt_commands[] = {
  { "rt", cmd_rt, "'> rt help': radio range test commands" },
  { NULL, NULL, NULL },
};

static struct shell_command_set_t rt_shell_set = {
  .next = NULL,
  .commands = rt_commands,
};
/*---------------------------------------------------------------------------*/
static void
set_summary_timer(void)
{
  if(cfg.summary_s > 0) {
    etimer_set(&summary_timer, (clock_time_t)cfg.summary_s * CLOCK_SECOND);
  } else {
    etimer_stop(&summary_timer);
  }
}
/*---------------------------------------------------------------------------*/
static void
set_probe_timer(void)
{
  etimer_set(&probe_timer, (clock_time_t)
             (((uint64_t)cfg.interval_ms * CLOCK_SECOND) / 1000));
}
/*---------------------------------------------------------------------------*/
static void
send_probe(void)
{
  /* The slot this probe takes holds a probe that is never answered. */
  uint32_t old = probe_slots[(me.seq + 1) % RT_PROBE_SLOTS].seq;

  if(old != 0 && cfg.verbose >= 2) {
    printf("no reply to probe #%" PRIu32 "\n", old);
  }
  send_msg(RT_TYPE_PROBE);
  if(me.remaining > 0 && --me.remaining == 0) {
    me.running = false;
    printf("test done\n");
    print_summary();
  }
}
/*---------------------------------------------------------------------------*/
PROCESS_THREAD(radio_range_test_process, ev, data)
{
  PROCESS_BEGIN();

  reset_peer();
  NETSTACK_RADIO.set_value(RADIO_PARAM_CHANNEL, RANGE_TEST_CONF_CHANNEL);
  NETSTACK_RADIO.set_value(RADIO_PARAM_TXPOWER,
                           get_radio(RADIO_CONST_TXPOWER_MAX));
  nullnet_set_input_callback(input_callback);
  shell_command_set_register(&rt_shell_set);
  ctimer_set(&led_timer, RT_LED_STEP, led_tick, NULL);
  set_summary_timer();

  printf("radio range test: ");
  print_addr(&linkaddr_node_addr);
  printf(" ch %d tx %d dBm. Responding to probes; 'rt start' or the "
         "button starts a test, 'rt help' lists commands.\n",
         (int)get_radio(RADIO_PARAM_CHANNEL),
         (int)get_radio(RADIO_PARAM_TXPOWER));

  while(1) {
    PROCESS_WAIT_EVENT();

    if(ev == PROCESS_EVENT_POLL && reply_pending) {
      reply_pending = false;
      send_msg(RT_TYPE_REPLY);
    } else if(ev == PROCESS_EVENT_CONTINUE) {
      /* Settings changed: (re)start timers. */
      if(me.running) {
        send_probe();
        set_probe_timer();
      }
      set_summary_timer();
    } else if(ev == PROCESS_EVENT_TIMER && data == &probe_timer) {
      if(me.running) {
        send_probe();
        etimer_reset(&probe_timer);
      }
    } else if(ev == PROCESS_EVENT_TIMER && data == &summary_timer) {
      if(peer.rx > 0 || me.running) {
        print_summary();
      }
      etimer_reset(&summary_timer);
#if PLATFORM_HAS_BUTTON
    } else if(ev == button_hal_press_event) {
      if(me.running) {
        stop_test();
      } else {
        start_test();
      }
#endif
    }
  }

  PROCESS_END();
}
/*---------------------------------------------------------------------------*/
