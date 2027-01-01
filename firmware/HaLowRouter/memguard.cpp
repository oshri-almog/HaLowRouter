// Internal-RAM guard for the HaLow data path. See memguard.h.
#include "memguard.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include "mmwlan.h"
#include "mmwlan_stats.h"
#include "mmhal_wlan.h"
#include "cJSON.h"
#include "logbuf.h"

// Floors are compared with heap_caps_get_free_size(MALLOC_CAP_INTERNAL), the same figure
// as the status "heap_free" (~100 KB on an RC32 with HaLow, Wi-Fi AP, Ethernet, USB up).
#ifndef HLR_MG_TX_FLOOR
#define HLR_MG_TX_FLOOR 49152        // below this, bulk HaLow TX data (> HLR_MG_SMALL bytes) is dropped
#endif
#ifndef HLR_MG_TX_SMALL_FLOOR
#define HLR_MG_TX_SMALL_FLOOR 24576  // small frames (ACK, ARP, DHCP, DNS replies...) still pass down to this
#endif
#ifndef HLR_MG_SMALL
#define HLR_MG_SMALL 600             // frame bytes that count as "small" (covers DHCP 346-590 B, most DNS)
#endif
#ifndef HLR_MG_RX_FLOOR
#define HLR_MG_RX_FLOOR 16384        // below this, 3 of 4 new HaLow RX frames are dropped (last resort)
#endif
#ifndef HLR_MG_TXWAIT_MS
#define HLR_MG_TXWAIT_MS 20          // longest the lwIP thread waits for a paused HaLow TX path
#endif
#define HLR_MG_FAILFAST_US 100000    // after a timed-out wait, don't wait at all for this long

static volatile uint32_t s_txGate, s_rxGate, s_waitTimeouts, s_waitMaxUs, s_waitTotalMs;
static volatile int64_t s_lastTimeoutUs = INT64_MIN / 2;
static volatile bool s_active = false;   // a wrapper ran: the --wrap link flags are in effect
static volatile bool s_txHold = false;   // a station restart is in progress: no new TX data
static volatile uint32_t s_txHeld;       // frames refused for that
static uint32_t s_lastSum = 0;
static bool s_halowUp = false;           // HaLow chip booted: UMAC stats can be read

// O(number of heap regions), no allocation; called per packet from task context only
// (lwIP thread, Morse driver / UMAC tasks; never from an ISR)
static inline size_t freeInternal() { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL); }
static inline void bump(volatile uint32_t &c) { __atomic_fetch_add(&c, 1, __ATOMIC_RELAXED); }

#ifdef HLR_HEAPWATCH
// Debug: count live Morse data packets handed out by the wrapped allocators. Each packet
// gets a counting ops table; its free hook restores the original ops and frees as before.
#include "mmpkt.h"
struct LiveCount {
  const struct mmpkt_ops *orig;
  struct mmpkt_ops ops;
  volatile int32_t n, bytes, maxN, maxBytes;
};
static void rxFree(void *p);
static void txFree(void *p);
static LiveCount s_rxLive = {nullptr, {rxFree}, 0, 0, 0, 0}, s_txLive = {nullptr, {txFree}, 0, 0, 0, 0};
static void liveFree(LiveCount &lc, void *p) {
  struct mmpkt *m = (struct mmpkt *)p;
  __atomic_fetch_sub(&lc.n, 1, __ATOMIC_RELAXED);
  __atomic_fetch_sub(&lc.bytes, (int32_t)m->buf_len, __ATOMIC_RELAXED);
  m->ops = lc.orig;
  lc.orig->free_mmpkt(p);
}
static void rxFree(void *p) { liveFree(s_rxLive, p); }
static void txFree(void *p) { liveFree(s_txLive, p); }
static struct mmpkt *liveTrack(LiveCount &lc, struct mmpkt *m) {
  if (!m || !m->ops || !m->ops->free_mmpkt) return m;
  if (!lc.orig) lc.orig = m->ops;
  if (m->ops != lc.orig) return m;   // a different pool: leave it alone
  m->ops = &lc.ops;
  int32_t n = __atomic_add_fetch(&lc.n, 1, __ATOMIC_RELAXED);
  int32_t b = __atomic_add_fetch(&lc.bytes, (int32_t)m->buf_len, __ATOMIC_RELAXED);
  if (n > lc.maxN) lc.maxN = n;
  if (b > lc.maxBytes) lc.maxBytes = b;
  return m;
}
#define LIVE_TRACK(lc, m) liveTrack(lc, m)
#else
#define LIVE_TRACK(lc, m) (m)
#endif

// Only referenced by mmipal's netif output (mmnetif_tx, lwIP thread): IP data only.
// EAPOL / management frames are allocated inside the UMAC and are not affected.
// Two tiers so that bulk traffic is refused first while the router's own small
// frames (TCP ACKs, ARP, DHCP, DNS) keep flowing a while longer.
extern "C" struct mmpkt *__real_mmwlan_alloc_mmpkt_for_tx(uint32_t payload_len, uint8_t tid);
extern "C" struct mmpkt *__wrap_mmwlan_alloc_mmpkt_for_tx(uint32_t payload_len, uint8_t tid) {
  s_active = true;
  if (s_txHold) {   // the station is being torn down: data must not race the disable
    bump(s_txHeld);
    return nullptr;
  }
  size_t f = freeInternal();
  if (f < HLR_MG_TX_SMALL_FLOOR || (f < HLR_MG_TX_FLOOR && payload_len > HLR_MG_SMALL)) {
    bump(s_txGate);
    return nullptr;   // mmnetif_tx returns ERR_MEM: the packet is dropped, nothing waits
  }
  return LIVE_TRACK(s_txLive, __real_mmwlan_alloc_mmpkt_for_tx(payload_len, tid));
}

// Only referenced by mmnetif_tx, which waits up to 1000 ms per packet in the lwIP thread.
// Capped, and right after a timed-out wait (the path is paused) not waited for at all,
// so a stalled HaLow link costs drops instead of stalling DHCP / DNS / web UI / HaLow RX.
// With timeout 0 the UMAC still re-checks the real state, so a resumed path is used at once.
extern "C" enum mmwlan_status __real_mmwlan_tx_wait_until_ready(uint32_t timeout_ms);
extern "C" enum mmwlan_status __wrap_mmwlan_tx_wait_until_ready(uint32_t timeout_ms) {
  s_active = true;
  int64_t t0 = esp_timer_get_time();
  uint32_t cap = t0 - s_lastTimeoutUs < HLR_MG_FAILFAST_US ? 0 : HLR_MG_TXWAIT_MS;
  enum mmwlan_status st = __real_mmwlan_tx_wait_until_ready(timeout_ms > cap ? cap : timeout_ms);
  int64_t t1 = esp_timer_get_time();
  uint32_t us = (uint32_t)(t1 - t0);
  if (us >= 1000) {
    if (us > s_waitMaxUs) s_waitMaxUs = us;
    s_waitTotalMs = s_waitTotalMs + us / 1000;   // lwIP thread only: no race
  }
  if (st != MMWLAN_SUCCESS) {
    s_lastTimeoutUs = t1;
    bump(s_waitTimeouts);   // mmnetif_tx drops the packet
  }
  return st;
}

// Referenced by the Morse driver (MM6108: pageset RX in the driver task; defragmentation
// in the UMAC task). Received frames are allocated as class TID0 before the frame is read,
// and on MM6108 that can include command responses and TX statuses (only chip firmware
// with pager-bypass support marks those MMHAL_WLAN_PKT_COMMAND). A NULL return drops the
// frame (the page goes back to the chip; the stock pool does the same at 64 packets).
// So this is the last-resort tier only, and even then 1 frame in 4 is admitted so that
// command responses, EAPOL and beacons keep getting through.
extern "C" struct mmpkt *__real_mmhal_wlan_alloc_mmpkt_for_rx(uint8_t pkt_class, uint32_t capacity,
                                                             uint32_t metadata_length);
extern "C" struct mmpkt *__wrap_mmhal_wlan_alloc_mmpkt_for_rx(uint8_t pkt_class, uint32_t capacity,
                                                             uint32_t metadata_length) {
  s_active = true;
  static uint32_t n = 0;
  if (pkt_class == MMHAL_WLAN_PKT_DATA_TID0 && freeInternal() < HLR_MG_RX_FLOOR && (++n & 3)) {
    bump(s_rxGate);
    return nullptr;
  }
  struct mmpkt *m = __real_mmhal_wlan_alloc_mmpkt_for_rx(pkt_class, capacity, metadata_length);
  return pkt_class == MMHAL_WLAN_PKT_DATA_TID0 ? LIVE_TRACK(s_rxLive, m) : m;
}

void memguardHalowUp() { s_halowUp = true; }

bool memguardTunnelRoom() {
  if (freeInternal() < HLR_MG_TX_FLOOR) return false;
  size_t ps = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
  return !ps || heap_caps_get_free_size(MALLOC_CAP_SPIRAM) >= 1024 * 1024;
}

void memguardTxHold(bool on) { s_txHold = on; }

void memguardJson(cJSON *o) {
  if (!o) return;
  cJSON_AddNumberToObject(o, "int_free", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
  cJSON_AddNumberToObject(o, "int_min", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  cJSON_AddNumberToObject(o, "int_largest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  cJSON_AddBoolToObject(o, "halow_guard_active", s_active);
  cJSON_AddNumberToObject(o, "halow_tx_dropped_lowmem", s_txGate);
  cJSON_AddNumberToObject(o, "halow_rx_dropped_lowmem", s_rxGate);
  cJSON_AddNumberToObject(o, "halow_tx_wait_timeouts", s_waitTimeouts);
  cJSON_AddNumberToObject(o, "halow_tx_wait_max_ms", s_waitMaxUs / 1000);
  cJSON_AddNumberToObject(o, "halow_tx_wait_total_ms", s_waitTotalMs);
  cJSON_AddNumberToObject(o, "halow_tx_held_restart", s_txHeld);
  struct mmwlan_stats_umac_data u;
  memset(&u, 0, sizeof(u));
  if (s_halowUp && mmwlan_get_umac_stats(&u) == MMWLAN_SUCCESS) {
    cJSON_AddNumberToObject(o, "umac_rxq_hwm", u.datapath_rxq_high_water_mark);
    cJSON_AddNumberToObject(o, "umac_txq_hwm", u.datapath_txq_high_water_mark);
    cJSON_AddNumberToObject(o, "umac_rxq_dropped", u.datapath_rxq_frames_dropped);
    cJSON_AddNumberToObject(o, "umac_txq_dropped", u.datapath_txq_frames_dropped);
    cJSON_AddNumberToObject(o, "driver_rx_alloc_failures", u.datapath_driver_rx_alloc_failures);
    cJSON_AddNumberToObject(o, "halow_chip_restarts", u.hw_restart_counter);   // by the driver's health check (1.10.2)
  }
}

bool memguardChanged() {
  uint32_t sum = s_txGate + s_rxGate + s_waitTimeouts + s_waitTotalMs;
  if (sum == s_lastSum) return false;
  s_lastSum = sum;
  return true;
}

void memguardLog() {
#ifdef HLR_HEAPWATCH
  logf("mem: live HaLow pkts rx %ld (%ld B, max %ld / %ld B) tx %ld (%ld B, max %ld / %ld B)", (long)s_rxLive.n,
       (long)s_rxLive.bytes, (long)s_rxLive.maxN, (long)s_rxLive.maxBytes, (long)s_txLive.n, (long)s_txLive.bytes,
       (long)s_txLive.maxN, (long)s_txLive.maxBytes);
#endif
  logf("mem: int free %u min %u; HaLow tx drop %lu rx drop %lu, wait timeouts %lu max %lu ms total %lu ms",
       (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
       (unsigned long)s_txGate, (unsigned long)s_rxGate, (unsigned long)s_waitTimeouts,
       (unsigned long)(s_waitMaxUs / 1000), (unsigned long)s_waitTotalMs);
}
