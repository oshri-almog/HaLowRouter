// WIZnet W5100 MAC + PHY for ESP-IDF esp_eth (see eth_w5100.h for how it hooks in).
//
// Socket 0 runs in MACRAW mode with the whole 8 KB RX / 8 KB TX buffer. The chip
// is polled (no INT on the common modules) by a task that wakes every 2 ms.
//
// Locking: one FreeRTOS mutex serialises every chip access between the RX task,
// transmit (tcpip task), the PHY link check (esp_timer task) and start/stop.
// Each multi-step sequence (one RX frame, one TX frame, a socket re-open, a chip
// re-init) runs entirely under it. SPI is done with the SPIClass given to
// w5100Select(); nothing else may sit on that bus because the W5100 keeps driving
// MISO while deselected (SEN is tied high on the modules).
//
// Recovery: inline socket CLOSE/OPEN for a bad RX header or a lost SEND_OK
// (erratum 1); a socket is never opened on a chip that lost its buffer setup.
// If the chip stops answering commands, hwOk drops, RX/TX back off, and the PHY
// link check (every 2 s) re-initialises the chip once it answers. If it stays
// silent, the link check pulses /RESET with backoff (the W5100 has no power-on
// reset, so a module that lost power may not come back by itself).
#include "eth_w5100.h"
#include "logbuf.h"

#include <new>
#include <stdarg.h>
#include <stddef.h>
#include <string.h>

#include <driver/gpio.h>
#include <esp_cpu.h>
#include <esp_eth.h>
#include <esp_rom_gpio.h>
#include <esp_rom_sys.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <soc/gpio_reg.h>

namespace {

// ---------------------------------------------------------------------------
// Chip constants (W5100 datasheet v1.2.8)
// ---------------------------------------------------------------------------
constexpr uint8_t OP_WRITE = 0xF0, OP_READ = 0x0F;

constexpr uint16_t REG_MR = 0x0000, REG_SHAR = 0x0009, REG_IMR = 0x0016, REG_RTR = 0x0017,
                   REG_RCR = 0x0019, REG_RMSR = 0x001A, REG_TMSR = 0x001B;
constexpr uint16_t S0_MR = 0x0400, S0_CR = 0x0401, S0_IR = 0x0402, S0_SR = 0x0403,
                   S0_TX_FSR = 0x0420, S0_TX_WR = 0x0424, S0_RX_RSR = 0x0426, S0_RX_RD = 0x0428;

constexpr uint8_t MR_RST = 0x80;
constexpr uint8_t SMR_MACRAW = 0x04;   // MF (0x40) clear: the chip passes everything, we filter
constexpr uint8_t CR_OPEN = 0x01, CR_CLOSE = 0x10, CR_SEND = 0x20, CR_RECV = 0x40;
constexpr uint8_t IR_SEND_OK = 0x10, IR_TIMEOUT = 0x08;
constexpr uint8_t SR_CLOSED = 0x00, SR_MACRAW = 0x42;
constexpr uint8_t MSR_8K_S0 = 0x03;    // RMSR/TMSR: socket 0 gets 8 KB, sockets 1-3 none
constexpr uint16_t RTR_RESET = 0x07D0; // reset value, used as the chip-presence check
constexpr uint8_t RCR_RESET_W5100 = 0x08, RCR_RESET_W5100S = 0x07;

constexpr uint16_t TX_BASE = 0x4000, RX_BASE = 0x6000, BUF_MASK = 0x1FFF;
constexpr uint32_t BUF_SIZE = 0x2000;

constexpr uint32_t MAX_FRAME = 1514;   // no FCS, no VLAN tag in MACRAW
constexpr uint32_t MIN_RX_FRAME = 14;
constexpr uint32_t MIN_TX_FRAME = 60;  // hardware padding is not documented for the W5100
constexpr uint32_t SPI_MAX_HZ = 13000000;   // SCLK period >= 70 ns
constexpr uint32_t SPI_DEFAULT_HZ = 8000000;

// Timeouts
constexpr int64_t CMD_TIMEOUT_US = 100000;     // Sn_CR back to 0
constexpr int64_t SOFT_RESET_TIMEOUT_US = 20000;
constexpr int64_t TX_FSR_TIMEOUT_US = 20000;
constexpr int64_t TX_DONE_TIMEOUT_US = 20000;  // erratum 1: SEND_OK may never come
constexpr uint32_t TX_LOCK_MS = 100;
constexpr uint32_t RX_LOCK_MS = 100;
constexpr uint32_t LINK_LOCK_MS = 200;
constexpr uint32_t CTRL_LOCK_MS = 1000;
constexpr TickType_t RX_POLL_TICKS = pdMS_TO_TICKS(2) ? pdMS_TO_TICKS(2) : 1;
constexpr int RX_BUDGET = 8;                   // frames per wake-up
constexpr int64_t RX_MAX_BUSY_US = 20000;      // then block a tick so IDLE (task WDT) runs
constexpr int64_t LOG_PERIOD_US = 1000000;
// Hardware reset of a silent chip: after 2 dead link checks (~4 s), then backoff
// doubling up to every 32 checks (~64 s) so an unplugged module is not hammered.
constexpr uint8_t HW_RESET_FIRST_CHECKS = 2, HW_RESET_MAX_CHECKS = 32;

// ---------------------------------------------------------------------------
// SPI access: one 4-byte frame [op][addr hi][addr lo][data] per byte, CS framed.
// ---------------------------------------------------------------------------
struct Bus {
  SPIClass *spi;
  uint32_t hz;
  volatile uint32_t *csSet;
  volatile uint32_t *csClr;
  uint32_t csMask;
};

void busInit(Bus &b, SPIClass *spi, int cs, uint32_t hz) {
  b.spi = spi;
  b.hz = hz;
  if (cs < 32) {
    b.csSet = (volatile uint32_t *)GPIO_OUT_W1TS_REG;
    b.csClr = (volatile uint32_t *)GPIO_OUT_W1TC_REG;
    b.csMask = 1u << cs;
  } else {
    b.csSet = (volatile uint32_t *)GPIO_OUT1_W1TS_REG;
    b.csClr = (volatile uint32_t *)GPIO_OUT1_W1TC_REG;
    b.csMask = 1u << (cs - 32);
  }
}

// One SPI transaction per block; CS is toggled per frame with direct register writes.
struct Txn {
  const Bus &b;
  explicit Txn(const Bus &bus) : b(bus) { b.spi->beginTransaction(SPISettings(b.hz, MSBFIRST, SPI_MODE0)); }
  ~Txn() { b.spi->endTransaction(); }
};

inline uint8_t frame(const Bus &b, uint8_t op, uint16_t addr, uint8_t data) {
  *b.csClr = b.csMask;
  uint32_t r = b.spi->transfer32(((uint32_t)op << 24) | ((uint32_t)addr << 8) | data);
  *b.csSet = b.csMask;
  return (uint8_t)r;   // read data is the 4th byte clocked in
}

inline uint16_t read16NL(const Bus &b, uint16_t a) {
  uint16_t hi = frame(b, OP_READ, a, 0);
  return (uint16_t)((hi << 8) | frame(b, OP_READ, (uint16_t)(a + 1), 0));
}

uint8_t rd8(const Bus &b, uint16_t a) {
  Txn t(b);
  return frame(b, OP_READ, a, 0);
}

void wr8(const Bus &b, uint16_t a, uint8_t v) {
  Txn t(b);
  frame(b, OP_WRITE, a, v);
}

// For registers only changed by commands (RX_RD, TX_WR, RTR): one high/low read.
uint16_t rd16(const Bus &b, uint16_t a) {
  Txn t(b);
  return read16NL(b, a);
}

void wr16(const Bus &b, uint16_t a, uint16_t v) {   // high byte first
  Txn t(b);
  frame(b, OP_WRITE, a, (uint8_t)(v >> 8));
  frame(b, OP_WRITE, (uint16_t)(a + 1), (uint8_t)v);
}

// TX_FSR / RX_RSR change while we read the two halves: read until two reads agree.
uint16_t rd16Stable(const Bus &b, uint16_t a) {
  Txn t(b);
  uint16_t prev = read16NL(b, a);
  for (int i = 0; i < 8; i++) {
    uint16_t v = read16NL(b, a);
    if (v == prev) return v;
    prev = v;
  }
  return prev;
}

void readBlock(const Bus &b, uint16_t a, uint8_t *dst, uint32_t n) {
  Txn t(b);
  for (uint32_t i = 0; i < n; i++) dst[i] = frame(b, OP_READ, (uint16_t)(a + i), 0);
}

void writeBlock(const Bus &b, uint16_t a, const uint8_t *src, uint32_t n) {
  Txn t(b);
  for (uint32_t i = 0; i < n; i++) frame(b, OP_WRITE, (uint16_t)(a + i), src[i]);
}

// Socket buffer copies: pointers are free-running 16-bit values, the buffer is
// base + (ptr & 0x1FFF) and wraps at 8 KB.
void rxRead(const Bus &b, uint16_t ptr, uint8_t *dst, uint32_t n) {
  uint32_t off = ptr & BUF_MASK;
  uint32_t first = n < BUF_SIZE - off ? n : BUF_SIZE - off;
  readBlock(b, (uint16_t)(RX_BASE + off), dst, first);
  if (n > first) readBlock(b, RX_BASE, dst + first, n - first);
}

void txWrite(const Bus &b, uint16_t ptr, const uint8_t *src, uint32_t n) {
  uint32_t off = ptr & BUF_MASK;
  uint32_t first = n < BUF_SIZE - off ? n : BUF_SIZE - off;
  writeBlock(b, (uint16_t)(TX_BASE + off), src, first);
  if (n > first) writeBlock(b, TX_BASE, src + first, n - first);
}

inline int64_t nowUs() { return esp_timer_get_time(); }

// ---------------------------------------------------------------------------
// Driver state
// ---------------------------------------------------------------------------
struct Selection {
  bool enabled;
  SPIClass *spi;
  int cs, rst;
  uint32_t hz;
};
Selection s_sel = {false, nullptr, -1, -1, 0};
volatile bool s_wrapActive = false;

W5100Stats s_stats = {};
portMUX_TYPE s_statMux = portMUX_INITIALIZER_UNLOCKED;

inline void statInc(uint32_t &c) {
  portENTER_CRITICAL(&s_statMux);
  c++;
  portEXIT_CRITICAL(&s_statMux);
}

inline void statAlive(bool alive) {
  portENTER_CRITICAL(&s_statMux);
  s_stats.alive = alive;
  portEXIT_CRITICAL(&s_statMux);
}

struct W5100Mac {
  esp_eth_mac_t parent;   // must stay first: esp_eth hands us &parent
  esp_eth_mediator_t *eth;
  Bus bus;
  SemaphoreHandle_t lock;
  volatile TaskHandle_t task;
  volatile bool taskExit;
  uint32_t taskStack, taskPrio;
  BaseType_t taskCore;
  uint8_t addr[6];
  volatile bool started;   // socket open, RX enabled (set_link UP)
  volatile bool hwOk;      // chip configured and answering commands
  volatile bool promisc;
  volatile bool closing;   // deinit/del in progress: do not (re)create the RX task
  int rstGpio;             // /RESET, -1 if not wired
  uint8_t deadChecks;      // consecutive link checks with no answer
  uint8_t hwResetAfter;    // dead checks before the next hardware reset (backoff)
  // event reporting: written under the lock, logged by the RX task (keeps
  // logf out of the tcpip and esp_timer tasks)
  const char *volatile lastEvent;
  uint32_t loggedResets;
  bool loggedAlive;
};

struct W5100Phy {
  esp_eth_phy_t parent;   // must stay first
  esp_eth_mediator_t *eth;
  uint32_t addr;
  eth_link_t link;
  int rstGpio;
};

W5100Mac *s_mac = nullptr;   // the one live W5100 MAC (the PHY checks the chip through it)

inline W5100Mac *macOf(esp_eth_mac_t *mac) { return reinterpret_cast<W5100Mac *>(mac); }
inline W5100Phy *phyOf(esp_eth_phy_t *phy) { return reinterpret_cast<W5100Phy *>(phy); }

inline bool lockTake(W5100Mac *m, uint32_t ms) { return xSemaphoreTake(m->lock, pdMS_TO_TICKS(ms)) == pdTRUE; }
inline void lockGive(W5100Mac *m) { xSemaphoreGive(m->lock); }

// /RESET pulse: low >= 2 us (1 ms used), then wait for the PLL (<= 10 ms; W5100S ~61 ms).
void pulseReset(int g) {
  if (g < 0) return;
  esp_rom_gpio_pad_select_gpio((uint32_t)g);
  gpio_set_direction((gpio_num_t)g, GPIO_MODE_OUTPUT);
  gpio_set_level((gpio_num_t)g, 0);
  esp_rom_delay_us(1000);
  gpio_set_level((gpio_num_t)g, 1);
  vTaskDelay(pdMS_TO_TICKS(70));
}

// ---------------------------------------------------------------------------
// Chip control (all with the driver lock held)
// ---------------------------------------------------------------------------

// Write Sn_CR and poll it back to 0 (= accepted). A timeout means the chip no
// longer answers sensibly: drop hwOk so RX/TX back off until the link check
// re-initialises it.
bool sockCmd(W5100Mac *m, uint8_t cmd) {
  const Bus &b = m->bus;
  wr8(b, S0_CR, cmd);
  int64_t t0 = nowUs();
  for (;;) {
    if (rd8(b, S0_CR) == 0) return true;
    int64_t el = nowUs() - t0;
    if (el > CMD_TIMEOUT_US) break;
    if (el > 1000) vTaskDelay(1);
    else esp_rom_delay_us(10);
  }
  log_w("command 0x%02x timeout", cmd);
  m->hwOk = false;
  m->lastEvent = "socket command timeout";
  return false;
}

// Soft reset and base configuration. Reset clears SHAR, so the cached MAC is
// rewritten here every time.
esp_err_t chipSetup(W5100Mac *m, uint16_t *rtrOut = nullptr) {
  const Bus &b = m->bus;
  m->hwOk = false;
  wr8(b, REG_MR, MR_RST);
  int64_t t0 = nowUs();
  while (rd8(b, REG_MR) & MR_RST) {
    if (nowUs() - t0 > SOFT_RESET_TIMEOUT_US) {
      if (rtrOut) *rtrOut = 0xFFFF;
      log_e("soft reset timeout");
      return ESP_FAIL;
    }
    vTaskDelay(1);
  }
  uint16_t rtr = rd16(b, REG_RTR);
  if (rtrOut) *rtrOut = rtr;
  if (rtr != RTR_RESET) {
    log_e("RTR=0x%04x, expected 0x%04x: no W5100 on the bus", rtr, RTR_RESET);
    return ESP_FAIL;
  }
  wr8(b, REG_IMR, 0);   // polled driver
  wr8(b, REG_RMSR, MSR_8K_S0);
  wr8(b, REG_TMSR, MSR_8K_S0);
  writeBlock(b, REG_SHAR, m->addr, 6);   // GAR/SUBR/SIPR stay 0: MACRAW does not use them
  if (rd8(b, REG_RMSR) != MSR_8K_S0) {
    log_e("RMSR readback failed");
    return ESP_FAIL;
  }
  m->hwOk = true;
  return ESP_OK;
}

// CLOSE (if needed) -> MACRAW -> OPEN, require SR == SOCK_MACRAW; retry once.
// RX_RD / TX_WR are read from the chip for every frame, never assumed.
bool sockOpen(W5100Mac *m) {
  const Bus &b = m->bus;
  // A chip that reset behind our back (module power blip) is back at 2 KB per
  // socket with SHAR=0; a socket opened on it would disagree with the 8 KB
  // pointer maths in rxRead/txWrite. Re-run the setup first.
  if ((rd8(b, REG_RMSR) != MSR_8K_S0 || rd8(b, REG_TMSR) != MSR_8K_S0) && chipSetup(m) != ESP_OK) {
    m->lastEvent = "chip re-init failed";
    return false;   // hwOk stays false: RX/TX back off until the link check re-initialises it
  }
  for (int attempt = 0; attempt < 2; attempt++) {
    if ((attempt > 0 || rd8(b, S0_SR) != SR_CLOSED) && !sockCmd(m, CR_CLOSE)) return false;
    wr8(b, S0_IR, 0xFF);   // drop stale SEND_OK / TIMEOUT
    wr8(b, S0_MR, SMR_MACRAW);
    if (!sockCmd(m, CR_OPEN)) return false;
    uint8_t sr = rd8(b, S0_SR);
    if (sr == SR_MACRAW) {
      m->hwOk = true;
      return true;
    }
    log_w("OPEN left SR=0x%02x", sr);
  }
  m->hwOk = false;
  m->lastEvent = "socket open failed";
  return false;
}

void sockRecover(W5100Mac *m, const char *why) {
  statInc(s_stats.resets);
  m->lastEvent = why;
  log_w("recovering socket: %s", why);
  sockOpen(m);
}

// One RX frame. Returns false when nothing (more) can be read now. *out gets a
// malloc'd frame for the stack, or nullptr if the frame was filtered/dropped.
bool rxOneLocked(W5100Mac *m, uint8_t **out, uint32_t *outLen) {
  const Bus &b = m->bus;
  uint16_t rsr = rd16Stable(b, S0_RX_RSR);
  if (rsr == 0) return false;
  uint16_t rd = rd16(b, S0_RX_RD);
  uint8_t h[2];
  rxRead(b, rd, h, 2);   // 2-byte big-endian length, includes itself; may wrap
  uint16_t hdr = (uint16_t)((h[0] << 8) | h[1]);
  if (rsr > BUF_SIZE || hdr < 2 + MIN_RX_FRAME || hdr > 2 + MAX_FRAME || hdr > rsr) {
    log_w("bad RX header 0x%04x (RSR %u)", hdr, rsr);
    statInc(s_stats.rxErrors);
    sockRecover(m, "bad RX header");
    return false;
  }
  uint32_t len = hdr - 2u;
  // Read the destination first so frames for other hosts are skipped without
  // copying them (the chip runs unfiltered so multicast reaches us).
  uint8_t dst[6];
  rxRead(b, (uint16_t)(rd + 2), dst, 6);
  bool want = m->promisc || (dst[0] & 0x01) || memcmp(dst, m->addr, 6) == 0;
  uint8_t *p = nullptr;
  if (want) {
    p = (uint8_t *)malloc(len);   // ownership passes to the stack (freed by the netif glue)
    if (p) {
      memcpy(p, dst, 6);
      rxRead(b, (uint16_t)(rd + 8), p + 6, len - 6);
    } else {
      statInc(s_stats.rxErrors);
    }
  }
  wr16(b, S0_RX_RD, (uint16_t)(rd + hdr));   // un-masked 16-bit pointer
  if (!sockCmd(m, CR_RECV)) {
    free(p);
    statInc(s_stats.rxErrors);
    return false;
  }
  *out = p;
  *outLen = len;
  return true;
}

esp_err_t txLocked(W5100Mac *m, const uint8_t *buf, uint32_t len) {
  if (!m->started || !m->hwOk) return ESP_FAIL;
  const Bus &b = m->bus;
  // One frame in flight, so the buffer is normally empty; a stuck FSR means trouble.
  int64_t t0 = nowUs();
  while (rd16Stable(b, S0_TX_FSR) < len) {
    if (nowUs() - t0 > TX_FSR_TIMEOUT_US) {
      sockRecover(m, "TX buffer full");
      return ESP_ERR_NO_MEM;
    }
    vTaskDelay(1);
  }
  uint16_t wr = rd16(b, S0_TX_WR);
  txWrite(b, wr, buf, len);
  wr16(b, S0_TX_WR, (uint16_t)(wr + len));
  if (!sockCmd(m, CR_SEND)) return ESP_FAIL;
  t0 = nowUs();
  for (;;) {
    uint8_t ir = rd8(b, S0_IR);
    if (ir & IR_SEND_OK) {
      wr8(b, S0_IR, (uint8_t)(ir & (IR_SEND_OK | IR_TIMEOUT)));   // write 1 to clear
      return ESP_OK;
    }
    int64_t el = nowUs() - t0;
    if (el > TX_DONE_TIMEOUT_US) {
      // Erratum 1: a frame received during SEND can leave SEND_OK unset forever.
      sockRecover(m, "SEND_OK timeout");
      return ESP_FAIL;
    }
    if (el > 2000) vTaskDelay(1);   // 1514 B take ~1.2 ms at 10 Mbit/s
    else esp_rom_delay_us(20);
  }
}

// RMSR is 0x55 after a reset, so anything else than our 0x03 means the chip lost its setup.
bool configLost(W5100Mac *m) {
  const Bus &b = m->bus;
  return rd8(b, REG_RMSR) != MSR_8K_S0 || (m->started && rd8(b, S0_SR) != SR_MACRAW);
}

// The chip does not answer. The W5100 has no power-on reset, so after a module
// power loss it can stay unresponsive until /RESET is pulsed. Every
// hwResetAfter dead checks (with backoff) pulse /RESET, or without a reset pin
// just try the MR soft reset, then run the full setup. Lock held.
bool hardRecover(W5100Mac *m) {
  if (++m->deadChecks < m->hwResetAfter) return false;
  m->deadChecks = 0;
  if (m->hwResetAfter < HW_RESET_MAX_CHECKS) m->hwResetAfter = (uint8_t)(m->hwResetAfter * 2);
  pulseReset(m->rstGpio);
  if (chipSetup(m) != ESP_OK) return false;   // MR soft reset, RTR check, buffers, SHAR
  if (m->started) sockOpen(m);
  statInc(s_stats.resets);
  m->lastEvent = m->rstGpio >= 0 ? "chip reset through /RESET" : "chip soft reset";
  return true;
}

// PHY link check: true while the chip answers. Re-initialises the chip if it
// answers but lost its configuration (e.g. module power-cycled), and resets it
// through /RESET if it stays silent.
bool checkAlive(W5100Mac *m) {
  if (!lockTake(m, LINK_LOCK_MS)) return s_stats.alive;   // busy: keep the last verdict
  const Bus &b = m->bus;
  bool alive = false;
  for (int i = 0; i < 3 && !alive; i++) alive = rd16(b, REG_RTR) == RTR_RESET;   // ride out one bad read
  if (!alive) {
    m->hwOk = false;
    alive = hardRecover(m);
  } else {
    m->deadChecks = 0;
    m->hwResetAfter = HW_RESET_FIRST_CHECKS;
    if (!m->hwOk || (configLost(m) && configLost(m))) {
      statInc(s_stats.resets);
      m->lastEvent = "chip re-initialised";
      if (chipSetup(m) == ESP_OK && m->started) sockOpen(m);
    }
  }
  lockGive(m);
  statAlive(alive);
  return alive;
}

// Logs state changes from the RX task (a plain task context).
void reportEvents(W5100Mac *m) {
  bool alive = s_stats.alive;
  if (alive != m->loggedAlive) {
    m->loggedAlive = alive;
    logf(alive ? "eth: W5100 answering again" : "eth: W5100 stopped answering on SPI (power / wiring?)");
  }
  uint32_t resets = s_stats.resets;
  if (resets != m->loggedResets) {
    const char *ev = m->lastEvent;
    logf("eth: W5100 recovery (%s), %lu so far", ev ? ev : "?", (unsigned long)resets);
    m->loggedResets = resets;
  }
}

// ---------------------------------------------------------------------------
// RX task
// ---------------------------------------------------------------------------
void rxTask(void *arg) {
  W5100Mac *m = (W5100Mac *)arg;
  int64_t lastBlock = nowUs(), lastLog = lastBlock;
  bool more = false;
  while (!m->taskExit) {
    TickType_t wait = more ? 0 : RX_POLL_TICKS;
    if (ulTaskNotifyTake(pdTRUE, wait) == 0 && wait) lastBlock = nowUs();
    if (m->taskExit) break;
    more = false;
    if (m->started) {
      for (int n = 0; n < RX_BUDGET && !m->taskExit; n++) {
        uint8_t *buf = nullptr;
        uint32_t len = 0;
        bool got = false;
        if (lockTake(m, RX_LOCK_MS)) {
          if (m->started && m->hwOk) got = rxOneLocked(m, &buf, &len);
          lockGive(m);
        }
        if (!got) break;
        if (buf) {
          statInc(s_stats.rxFrames);
          m->eth->stack_input(m->eth, buf, len);   // the stack owns buf from here on
        }
        if (n == RX_BUDGET - 1) more = true;
      }
    }
    int64_t now = nowUs();
    if (now - lastBlock > RX_MAX_BUSY_US) {
      vTaskDelay(1);
      lastBlock = nowUs();
    }
    if (now - lastLog > LOG_PERIOD_US) {
      lastLog = now;
      reportEvents(m);
    }
  }
  m->task = nullptr;   // handshake for taskStop()
  vTaskDelete(nullptr);
}

void taskStop(W5100Mac *m) {
  if (!m->task) return;
  m->taskExit = true;
  xTaskNotifyGive(m->task);
  for (int i = 0; i < 200 && m->task; i++) vTaskDelay(pdMS_TO_TICKS(5));
  TaskHandle_t t = m->task;
  if (t) {
    // Stuck: delete it while holding the driver lock so it is not inside an SPI transaction.
    log_e("RX task did not exit, deleting it");
    bool locked = lockTake(m, CTRL_LOCK_MS);
    vTaskDelete(t);
    m->task = nullptr;
    if (locked) lockGive(m);
  }
}

// The RX task is created by the first link check, which esp_eth runs only from
// esp_eth_start(). If ETH.begin() fails after the driver is installed but before
// it is started, ETH.end() cannot uninstall it (esp_eth_stop refuses a driver that
// never started), so a task created in init would be left polling forever.
bool taskEnsure(W5100Mac *m) {
  if (m->task) return true;
  if (m->closing) return false;
  m->taskExit = false;
  TaskHandle_t t = nullptr;
  if (xTaskCreatePinnedToCore(rxTask, "w5100_tsk", m->taskStack, m, m->taskPrio, &t, m->taskCore) != pdPASS) {
    log_e("create RX task failed");   // link stays down; retried on the next check
    return false;
  }
  m->task = t;
  return true;
}

// ---------------------------------------------------------------------------
// esp_eth_mac_t ops
// ---------------------------------------------------------------------------
esp_err_t macSetMediator(esp_eth_mac_t *mac, esp_eth_mediator_t *eth) {
  if (!eth) return ESP_ERR_INVALID_ARG;
  macOf(mac)->eth = eth;
  return ESP_OK;
}

esp_err_t macInit(esp_eth_mac_t *mac) {
  W5100Mac *m = macOf(mac);
  esp_eth_mediator_t *eth = m->eth;
  m->closing = false;
  esp_err_t ret = eth->on_state_changed(eth, ETH_STATE_LLINIT, nullptr);
  if (ret == ESP_OK) {
    uint16_t rtr = 0;
    xSemaphoreTake(m->lock, portMAX_DELAY);
    ret = chipSetup(m, &rtr);
    lockGive(m);
    if (ret != ESP_OK) logf("eth: W5100 init failed (RTR=0x%04X, expected 0x%04X)", rtr, RTR_RESET);
    // the RX task is started by the first link check (taskEnsure)
  }
  if (ret != ESP_OK) {
    eth->on_state_changed(eth, ETH_STATE_DEINIT, nullptr);
    return ret;
  }
  m->loggedAlive = true;
  m->loggedResets = s_stats.resets;
  statAlive(true);
  return ESP_OK;
}

esp_err_t macStart(esp_eth_mac_t *mac) {
  W5100Mac *m = macOf(mac);
  if (!lockTake(m, CTRL_LOCK_MS)) return ESP_ERR_TIMEOUT;
  esp_err_t ret = ESP_OK;
  if (!m->hwOk && chipSetup(m) != ESP_OK) ret = ESP_FAIL;
  else if (!sockOpen(m)) ret = ESP_FAIL;
  m->started = ret == ESP_OK;
  lockGive(m);
  TaskHandle_t t = m->task;
  if (ret == ESP_OK && t) xTaskNotifyGive(t);
  return ret;
}

// Always succeeds: a failed link-down would leave esp_eth stuck in link UP.
esp_err_t macStop(esp_eth_mac_t *mac) {
  W5100Mac *m = macOf(mac);
  m->started = false;
  if (lockTake(m, CTRL_LOCK_MS)) {
    if (m->hwOk) sockCmd(m, CR_CLOSE);
    lockGive(m);
  }
  return ESP_OK;
}

esp_err_t macDeinit(esp_eth_mac_t *mac) {
  W5100Mac *m = macOf(mac);
  m->closing = true;
  macStop(mac);
  taskStop(m);
  if (m->eth) m->eth->on_state_changed(m->eth, ETH_STATE_DEINIT, nullptr);
  return ESP_OK;
}

esp_err_t macDel(esp_eth_mac_t *mac) {
  W5100Mac *m = macOf(mac);
  m->closing = true;
  m->started = false;
  taskStop(m);
  if (s_mac == m) s_mac = nullptr;
  if (m->lock) vSemaphoreDelete(m->lock);
  delete m;
  return ESP_OK;
}

// The W5100 has no PHY registers.
esp_err_t macWritePhyReg(esp_eth_mac_t *, uint32_t, uint32_t, uint32_t) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t macReadPhyReg(esp_eth_mac_t *, uint32_t, uint32_t, uint32_t *reg_value) {
  if (reg_value) *reg_value = 0;
  return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t macSetAddr(esp_eth_mac_t *mac, uint8_t *addr) {
  if (!addr) return ESP_ERR_INVALID_ARG;
  W5100Mac *m = macOf(mac);
  if (!lockTake(m, CTRL_LOCK_MS)) return ESP_ERR_TIMEOUT;
  memcpy(m->addr, addr, 6);
  if (m->hwOk) writeBlock(m->bus, REG_SHAR, m->addr, 6);   // otherwise written by the next chipSetup
  lockGive(m);
  return ESP_OK;
}

esp_err_t macGetAddr(esp_eth_mac_t *mac, uint8_t *addr) {
  if (!addr) return ESP_ERR_INVALID_ARG;
  memcpy(addr, macOf(mac)->addr, 6);
  return ESP_OK;
}

esp_err_t macSetSpeed(esp_eth_mac_t *, eth_speed_t speed) {
  return speed == ETH_SPEED_10M || speed == ETH_SPEED_100M ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t macSetDuplex(esp_eth_mac_t *, eth_duplex_t duplex) {
  return duplex == ETH_DUPLEX_HALF || duplex == ETH_DUPLEX_FULL ? ESP_OK : ESP_ERR_INVALID_ARG;
}

esp_err_t macSetLink(esp_eth_mac_t *mac, eth_link_t link) {
  switch (link) {
    case ETH_LINK_UP: return macStart(mac);
    case ETH_LINK_DOWN: return macStop(mac);
    default: return ESP_ERR_INVALID_ARG;
  }
}

esp_err_t macSetPromiscuous(esp_eth_mac_t *mac, bool enable) {
  macOf(mac)->promisc = enable;   // the chip is always unfiltered; this only widens the software filter
  return ESP_OK;
}

esp_err_t macEnableFlowCtrl(esp_eth_mac_t *, bool) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t macSetPeerPauseAbility(esp_eth_mac_t *, uint32_t) { return ESP_ERR_NOT_SUPPORTED; }

esp_err_t macTransmit(esp_eth_mac_t *mac, uint8_t *buf, uint32_t len) {
  W5100Mac *m = macOf(mac);
  if (!buf || len == 0 || len > MAX_FRAME) return ESP_ERR_INVALID_ARG;
  uint8_t pad[MIN_TX_FRAME];
  if (len < MIN_TX_FRAME) {
    memcpy(pad, buf, len);
    memset(pad + len, 0, MIN_TX_FRAME - len);
    buf = pad;
    len = MIN_TX_FRAME;
  }
  if (!lockTake(m, TX_LOCK_MS)) {
    statInc(s_stats.txErrors);
    return ESP_ERR_TIMEOUT;
  }
  esp_err_t ret = txLocked(m, buf, len);
  lockGive(m);
  if (ret == ESP_OK) {
    statInc(s_stats.txFrames);
    TaskHandle_t t = m->task;
    if (t) xTaskNotifyGive(t);   // a reply is likely: poll RX now
  } else {
    statInc(s_stats.txErrors);
  }
  return ret;
}

// argc (buffer, length) pairs, concatenated into one frame (same convention as
// the internal EMAC's transmit_vargs in this IDF).
esp_err_t macTransmitVargs(esp_eth_mac_t *mac, uint32_t argc, va_list args) {
  va_list a;
  va_copy(a, args);
  uint32_t total = 0;
  for (uint32_t i = 0; i < argc; i++) {
    (void)va_arg(a, uint8_t *);
    total += va_arg(a, uint32_t);
  }
  va_end(a);
  if (total == 0 || total > MAX_FRAME) return ESP_ERR_INVALID_ARG;
  uint8_t *f = (uint8_t *)malloc(total);
  if (!f) return ESP_ERR_NO_MEM;
  uint32_t off = 0;
  for (uint32_t i = 0; i < argc; i++) {
    uint8_t *p = va_arg(args, uint8_t *);
    uint32_t l = va_arg(args, uint32_t);
    memcpy(f + off, p, l);
    off += l;
  }
  esp_err_t ret = macTransmit(mac, f, total);
  free(f);
  return ret;
}

// esp_eth never calls receive(); frames are pushed by the RX task.
esp_err_t macReceive(esp_eth_mac_t *, uint8_t *, uint32_t *length) {
  if (length) *length = 0;
  return ESP_ERR_NOT_SUPPORTED;
}

esp_eth_mac_t *macNew(const eth_mac_config_t *mc) {
  if (!mc || !s_sel.spi || s_sel.cs < 0) {
    log_e("W5100 selected without SPI bus / CS pin");
    return nullptr;
  }
  W5100Mac *m = new (std::nothrow) W5100Mac();
  if (!m) return nullptr;
  m->lock = xSemaphoreCreateMutex();
  if (!m->lock) {
    delete m;
    return nullptr;
  }
  busInit(m->bus, s_sel.spi, s_sel.cs, s_sel.hz);
  m->rstGpio = s_sel.rst;
  m->hwResetAfter = HW_RESET_FIRST_CHECKS;
  m->taskStack = mc->rx_task_stack_size < 3072 ? 3072 : mc->rx_task_stack_size;
  m->taskPrio = mc->rx_task_prio;
  m->taskCore = (mc->flags & ETH_MAC_FLAG_PIN_TO_CORE) ? (BaseType_t)esp_cpu_get_core_id() : tskNO_AFFINITY;

  esp_eth_mac_t &p = m->parent;
  p.set_mediator = macSetMediator;
  p.init = macInit;
  p.deinit = macDeinit;
  p.start = macStart;
  p.stop = macStop;
  p.transmit = macTransmit;
  p.transmit_vargs = macTransmitVargs;
  p.receive = macReceive;
  p.read_phy_reg = macReadPhyReg;
  p.write_phy_reg = macWritePhyReg;
  p.set_addr = macSetAddr;
  p.get_addr = macGetAddr;
  p.set_speed = macSetSpeed;
  p.set_duplex = macSetDuplex;
  p.set_link = macSetLink;
  p.set_promiscuous = macSetPromiscuous;
  p.enable_flow_ctrl = macEnableFlowCtrl;
  p.set_peer_pause_ability = macSetPeerPauseAbility;
  p.custom_ioctl = nullptr;   // like the W5500 driver: no custom commands
  p.del = macDel;

  portENTER_CRITICAL(&s_statMux);
  s_stats = W5100Stats{};
  portEXIT_CRITICAL(&s_statMux);
  s_mac = m;
  return &m->parent;
}

// ---------------------------------------------------------------------------
// esp_eth_phy_t ops: link = "the chip answers", nominal 100 Mbit/s full duplex
// ---------------------------------------------------------------------------
esp_err_t phySetMediator(esp_eth_phy_t *phy, esp_eth_mediator_t *eth) {
  if (!eth) return ESP_ERR_INVALID_ARG;
  phyOf(phy)->eth = eth;
  return ESP_OK;
}

esp_err_t phyReset(esp_eth_phy_t *phy) {
  phyOf(phy)->link = ETH_LINK_DOWN;   // re-reported by the next get_link
  return ESP_OK;
}

esp_err_t phyResetHw(esp_eth_phy_t *phy) {
  pulseReset(phyOf(phy)->rstGpio);
  return ESP_OK;
}

esp_err_t phyInit(esp_eth_phy_t *) { return ESP_OK; }
esp_err_t phyDeinit(esp_eth_phy_t *) { return ESP_OK; }

// The W5100 PHY always auto-negotiates (strap pins); nothing to control.
esp_err_t phyAutonegoCtrl(esp_eth_phy_t *phy, eth_phy_autoneg_cmd_t cmd, bool *en) {
  if (!en) return ESP_ERR_INVALID_ARG;
  switch (cmd) {
    case ESP_ETH_PHY_AUTONEGO_RESTART:
      phyOf(phy)->link = ETH_LINK_DOWN;   // as the W5500 PHY: re-report on the next check
      *en = true;
      return ESP_OK;
    case ESP_ETH_PHY_AUTONEGO_EN:
    case ESP_ETH_PHY_AUTONEGO_G_STAT:
      *en = true;
      return ESP_OK;
    case ESP_ETH_PHY_AUTONEGO_DIS:
      return ESP_ERR_NOT_SUPPORTED;
    default:
      return ESP_ERR_INVALID_ARG;
  }
}

esp_err_t phyGetLink(esp_eth_phy_t *phy) {
  W5100Phy *p = phyOf(phy);
  esp_eth_mediator_t *eth = p->eth;
  W5100Mac *m = s_mac;
  bool alive = m && taskEnsure(m) && checkAlive(m);   // checkAlive takes and releases the driver lock
  eth_link_t link = alive ? ETH_LINK_UP : ETH_LINK_DOWN;
  if (link == p->link || !eth) return ESP_OK;
  esp_err_t ret = ESP_OK;
  if (link == ETH_LINK_UP) {
    // same order as the W5500 PHY: speed, duplex, then link
    ret = eth->on_state_changed(eth, ETH_STATE_SPEED, (void *)(uintptr_t)ETH_SPEED_100M);
    if (ret == ESP_OK) ret = eth->on_state_changed(eth, ETH_STATE_DUPLEX, (void *)(uintptr_t)ETH_DUPLEX_FULL);
  }
  // mac->set_link runs inside this call and takes the driver lock itself
  if (ret == ESP_OK) ret = eth->on_state_changed(eth, ETH_STATE_LINK, (void *)(uintptr_t)link);
  if (ret != ESP_OK) {
    // Leave p->link as it was so the next check (2 s) retries. Returning the error
    // would fail esp_eth_start() (the first check runs inside it) before it arms
    // the link timer, and ETH.end() could then not clean up the driver.
    log_w("link %s report failed (%s), retrying", link == ETH_LINK_UP ? "up" : "down", esp_err_to_name(ret));
    return ESP_OK;
  }
  p->link = link;
  return ESP_OK;
}

esp_err_t phySetLink(esp_eth_phy_t *phy, eth_link_t link) {
  W5100Phy *p = phyOf(phy);
  if (p->link == link) return ESP_OK;
  p->link = link;
  return p->eth ? p->eth->on_state_changed(p->eth, ETH_STATE_LINK, (void *)(uintptr_t)link) : ESP_OK;
}

esp_err_t phyPwrctl(esp_eth_phy_t *, bool) { return ESP_OK; }

esp_err_t phySetAddr(esp_eth_phy_t *phy, uint32_t addr) {
  phyOf(phy)->addr = addr;
  return ESP_OK;
}

esp_err_t phyGetAddr(esp_eth_phy_t *phy, uint32_t *addr) {
  if (!addr) return ESP_ERR_INVALID_ARG;
  *addr = phyOf(phy)->addr;
  return ESP_OK;
}

esp_err_t phyAdvertisePause(esp_eth_phy_t *, uint32_t) { return ESP_OK; }
esp_err_t phyLoopback(esp_eth_phy_t *, bool) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t phySetSpeed(esp_eth_phy_t *, eth_speed_t) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t phySetDuplex(esp_eth_phy_t *, eth_duplex_t) { return ESP_ERR_NOT_SUPPORTED; }

esp_err_t phyDel(esp_eth_phy_t *phy) {
  delete phyOf(phy);
  return ESP_OK;
}

esp_eth_phy_t *phyNew(const eth_phy_config_t *cfg) {
  if (!cfg) return nullptr;
  W5100Phy *p = new (std::nothrow) W5100Phy();
  if (!p) return nullptr;
  p->addr = (uint32_t)cfg->phy_addr;
  p->link = ETH_LINK_DOWN;
  p->rstGpio = cfg->reset_gpio_num >= 0 ? cfg->reset_gpio_num : s_sel.rst;
  esp_eth_phy_t &q = p->parent;
  q.set_mediator = phySetMediator;
  q.reset = phyReset;
  q.reset_hw = phyResetHw;
  q.init = phyInit;
  q.deinit = phyDeinit;
  q.autonego_ctrl = phyAutonegoCtrl;
  q.get_link = phyGetLink;
  q.set_link = phySetLink;
  q.pwrctl = phyPwrctl;
  q.set_addr = phySetAddr;
  q.get_addr = phyGetAddr;
  q.advertise_pause_ability = phyAdvertisePause;
  q.loopback = phyLoopback;
  q.set_speed = phySetSpeed;
  q.set_duplex = phySetDuplex;
  q.custom_ioctl = nullptr;
  q.del = phyDel;
  return &p->parent;
}

}  // namespace

// ---------------------------------------------------------------------------
// Linker wraps (-Wl,--wrap=esp_eth_mac_new_w5500 -Wl,--wrap=esp_eth_phy_new_w5500)
// ---------------------------------------------------------------------------
extern "C" esp_eth_mac_t *__real_esp_eth_mac_new_w5500(const eth_w5500_config_t *, const eth_mac_config_t *);
extern "C" esp_eth_phy_t *__real_esp_eth_phy_new_w5500(const eth_phy_config_t *);

extern "C" esp_eth_mac_t *__wrap_esp_eth_mac_new_w5500(const eth_w5500_config_t *w5500_config,
                                                        const eth_mac_config_t *mac_config) {
  s_wrapActive = true;
  if (!w5500_config && !mac_config) return nullptr;   // link check from w5100WrapActive()
  if (!s_sel.enabled) return __real_esp_eth_mac_new_w5500(w5500_config, mac_config);
  // custom_spi_driver / spi_host / int_gpio are W5500-specific: SPI is done here.
  return macNew(mac_config);
}

extern "C" esp_eth_phy_t *__wrap_esp_eth_phy_new_w5500(const eth_phy_config_t *config) {
  s_wrapActive = true;
  if (!s_sel.enabled) return __real_esp_eth_phy_new_w5500(config);
  return phyNew(config);
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------
void w5100Select(bool enable, SPIClass *spi, int csPin, int rstPin, uint32_t spiHz) {
  if (!enable) {
    s_sel = Selection{};
    s_sel.cs = s_sel.rst = -1;
    return;
  }
  uint32_t hz = spiHz ? spiHz : SPI_DEFAULT_HZ;
  if (hz > SPI_MAX_HZ) hz = SPI_MAX_HZ;
  s_sel.spi = spi;
  s_sel.cs = csPin;
  s_sel.rst = rstPin;
  s_sel.hz = hz;
  s_sel.enabled = true;
}

bool w5100Selected() { return s_sel.enabled; }

bool w5100WrapActive() {
  static bool checked = false;
  if (!s_wrapActive && !checked) {
    checked = true;
    // With --wrap this reference resolves to __wrap_esp_eth_mac_new_w5500 above,
    // which sets the flag and returns nullptr for null arguments. Without it the
    // real W5500 constructor runs, rejects the null arguments and returns nullptr.
    esp_eth_mac_new_w5500(nullptr, nullptr);
  }
  return s_wrapActive;
}

bool w5100Probe(SPIClass &spi, int csPin) {
  if (csPin < 0) return false;
  Bus b;
  busInit(b, &spi, csPin, 1000000);
  wr8(b, REG_MR, MR_RST);
  int64_t t0 = nowUs();
  while (rd8(b, REG_MR) & MR_RST) {
    if (nowUs() - t0 > SOFT_RESET_TIMEOUT_US) return false;
    vTaskDelay(1);
  }
  if (rd16(b, REG_RTR) != RTR_RESET) return false;   // 0x07D0 on both chips
  uint8_t rcr = rd8(b, REG_RCR);
  return rcr == RCR_RESET_W5100 || rcr == RCR_RESET_W5100S;
}

void w5100GetStats(W5100Stats *out) {
  if (!out) return;
  portENTER_CRITICAL(&s_statMux);
  *out = s_stats;
  portEXIT_CRITICAL(&s_statMux);
}
