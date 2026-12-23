// USB networking: TinyUSB CDC-NCM (routed LAN) + CDC-ACM (console) on the
// ESP32-S3 OTG port. See usbnet.h for the overview.
//
// Tasks and ownership
//   usbd task (core 1, prio 10): usb_new_phy, tusb_init, tud_task_ext and every
//     other tud_* call. After each tud_task_ext() it runs service(): NCM transmit
//     queue, console buffers, link detection, stall watchdog, reboot-to-ROM.
//   tcpip thread: usbTransmit() copies a frame into the TX queue and wakes the
//     usbd task (usbd_defer_func, at most one wake-up queued).
//   loop task: usbnetLoop() applies link changes to lwIP (tcpip_callback) and
//     tells netmgr (DHCP server, NAPT; "wan" mode: the uplink's address changes);
//     the console reads through UsbConsole.
//
// halow_if.h must come first: it sets LWIP_NETIF_LINK_CALLBACK before lwIP headers
// so struct netif matches the precompiled libraries.
#include "halow_if.h"
#include <esp_netif.h>
#include <esp_netif_net_stack.h>
#include <esp_mac.h>
#include <esp_system.h>
#include <esp_heap_caps.h>
#include <esp_rom_sys.h>
#include <esp_private/usb_phy.h>
#include <soc/rtc_cntl_reg.h>
#include <soc/system_reg.h>
#include <soc/usb_serial_jtag_reg.h>
#include <soc/usb_wrap_struct.h>
#include <lwip/tcpip.h>
#include <lwip/netif.h>
#include <lwip/dhcp.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>

#include "tusb.h"
#include "device/usbd_pvt.h"   // usbd_defer_func, usbd_edpt_busy

#include "usbnet.h"
#include "config.h"
#include "logbuf.h"
#include "netmgr.h"
#include "uplinks.h"

// ---------------------------------------------------------------------------
// USB identity
// ---------------------------------------------------------------------------
// VID 0x303A is Espressif's. 0x4071 is a development/test PID: request a
// dedicated PID (github.com/espressif/usb-pids) before shipping devices in volume.
static const uint16_t kUsbVid = 0x303A;
static const uint16_t kUsbPid = 0x4071;
static const uint8_t MS_OS_VENDOR_CODE = 1;

enum { ITF_CDC = 0, ITF_CDC_DATA, ITF_NCM, ITF_NCM_DATA, ITF_TOTAL };
enum { STR_LANGID = 0, STR_MANUFACTURER, STR_PRODUCT, STR_SERIAL, STR_CDC, STR_NCM, STR_MAC, STR_COUNT };

static const uint8_t EP_CDC_NOTIF = 0x81, EP_CDC_OUT = 0x02, EP_CDC_IN = 0x82;
static const uint8_t EP_NCM_NOTIF = 0x83, EP_NCM_OUT = 0x04, EP_NCM_IN = 0x84;

#define CONFIG_TOTAL_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_CDC_NCM_DESC_LEN)

static const uint8_t kConfigDesc[] = {
  // config 1, 4 interfaces, no string, bus powered, 500 mA (HaLow TX peaks; see docs on phone hosts)
  TUD_CONFIG_DESCRIPTOR(1, ITF_TOTAL, 0, CONFIG_TOTAL_LEN, 0, 500),
  // CDC-ACM console: notification EP 8 bytes, bulk 64
  TUD_CDC_DESCRIPTOR(ITF_CDC, STR_CDC, EP_CDC_NOTIF, 8, EP_CDC_OUT, EP_CDC_IN, 64),
  // CDC-NCM: notification EP 64 bytes every 50 ms, bulk 64, max segment 1514
  TUD_CDC_NCM_DESCRIPTOR(ITF_NCM, STR_NCM, STR_MAC, EP_NCM_NOTIF, 64, EP_NCM_OUT, EP_NCM_IN, 64, CFG_TUD_NET_MTU, 50,
                         (uint8_t)((uint8_t)NCM_NETWORK_CAPS_ETH_FILTER | (uint8_t)NCM_NETWORK_CAPS_NTB_INPUT_SIZE)),
};
static_assert(sizeof(kConfigDesc) == CONFIG_TOTAL_LEN, "configuration descriptor length");

// BOS with the Microsoft OS 2.0 platform capability: Windows 10 does not bind its
// NCM driver by class code, the function subset gives the NCM function the
// compatible ID "WINNCM" (Windows 11 binds by class code and ignores it).
#define MS_OS_20_SET_LEN (10 + 8 + 8 + 20)
#define BOS_TOTAL_LEN (TUD_BOS_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN)

static const uint8_t kBosDesc[] = {
  TUD_BOS_DESCRIPTOR(BOS_TOTAL_LEN, 1),
  TUD_BOS_MS_OS_20_DESCRIPTOR(MS_OS_20_SET_LEN, MS_OS_VENDOR_CODE),
};
static_assert(sizeof(kBosDesc) == BOS_TOTAL_LEN, "BOS length");

static const uint8_t kMsOs20Set[] = {
  // set header: length, type, Windows version (8.1+), total length
  U16_TO_U8S_LE(0x000A), U16_TO_U8S_LE(MS_OS_20_SET_HEADER_DESCRIPTOR), U32_TO_U8S_LE(0x06030000),
  U16_TO_U8S_LE(MS_OS_20_SET_LEN),
  // configuration subset header: length, type, configuration index, reserved, subset length
  U16_TO_U8S_LE(0x0008), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_CONFIGURATION), 0, 0,
  U16_TO_U8S_LE(MS_OS_20_SET_LEN - 0x0A),
  // function subset header: length, type, first interface of the NCM function, reserved, subset length
  U16_TO_U8S_LE(0x0008), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_FUNCTION), ITF_NCM, 0,
  U16_TO_U8S_LE(0x0008 + 0x0014),
  // compatible ID: length, type, "WINNCM", sub-compatible ID empty
  U16_TO_U8S_LE(0x0014), U16_TO_U8S_LE(MS_OS_20_FEATURE_COMPATBLE_ID),
  'W', 'I', 'N', 'N', 'C', 'M', 0, 0,
  0, 0, 0, 0, 0, 0, 0, 0,
};
static_assert(sizeof(kMsOs20Set) == MS_OS_20_SET_LEN, "MS OS 2.0 set length");

// bcdDevice from FW_VERSION "M.m.p" -> 0xMMmp (1.2.0 -> 0x0120)
static uint16_t fwBcd() {
  int a = 0, b = 0, c = 0;
  sscanf(FW_VERSION, "%d.%d.%d", &a, &b, &c);
  return (uint16_t)(((a % 100) / 10) << 12 | ((a % 10) << 8) | ((b % 10) << 4) | (c % 10));
}

static tusb_desc_device_t s_devDesc;
static char s_serial[13];
static uint16_t s_str[33];

// iMACAddress: the MAC the host gives its USB network interface (read by the NCM class)
uint8_t tud_network_mac_address[6];

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------

struct TxItem {
  uint16_t len;
  uint8_t data[];
};

static const int TX_QUEUE_LEN = 24;
static const uint32_t STALL_MS = 1000;           // queued frames and no progress for this long
static const uint32_t RECONNECT_MS = 800;        // D+ released this long on a stall reset
static const uint32_t STALL_BACKOFF_MAX_MS = 60000;

static TaskHandle_t s_task = nullptr;
static QueueHandle_t s_txq = nullptr;
static usb_phy_handle_t s_phy = nullptr;
static esp_netif_t *s_netif = nullptr;
static uint8_t s_devMac[6], s_hostMac[6];
static const char *s_error = nullptr;

static volatile bool s_running = false;      // tusb_init done, usbd queue exists
static volatile bool s_otgActive = false;    // OTG owns the PHY (console -> CDC)
static volatile bool s_phyActive = false;    // OTG PHY configured (for the shutdown handler)
static volatile bool s_maintRequest = false; // reboot once with USB networking paused (for flashing)
static volatile bool s_wakePending = false;
static volatile bool s_dataActive = false;   // computed in the usbd task
static volatile bool s_mounted = false, s_suspended = false;
// Set when the stall watchdog drops off the bus, cleared by tud_mount_cb. A soft
// disconnect does not reset TinyUSB's configuration / NCM alt setting (only a bus
// reset does), so tud_ready() && tud_network_data_active() stay true until the
// host has re-enumerated; the link must not come back up on that stale state.
static volatile bool s_awaitReenum = false;
static bool s_linkApplied = false;           // loop task only
static bool s_dhcpStarted = false;           // "wan" mode, DHCP: tcpip thread only
static uint32_t s_ulIp = 0, s_ulGw = 0;      // "wan" mode: the uplink address last seen (loop task)

static volatile uint32_t s_rxFrames, s_txFrames, s_rxDrops, s_txDrops, s_stallResets;

// usbd task only
static uint32_t s_txProgressAt = 0, s_reconnectAt = 0;
static uint32_t s_stallMs = STALL_MS, s_lastStallAt = 0;

// ---------------------------------------------------------------------------
// PHY ownership
// ---------------------------------------------------------------------------

// Give the internal PHY back to USB-Serial/JTAG with its default pull-ups.
static void phyToUsj() {
  CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL);
  CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PHY_SEL | USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
  SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_USB_PAD_ENABLE | USB_SERIAL_JTAG_DP_PULLUP);
}

static void bootStateInit();

// A panic or watchdog reset only resets the CPU: the OTG core and USB_WRAP keep
// running with D+ pulled up and the RTC PHY select survives, so the host still
// talks to the old configured device. Detach first (both pull-ups forced off,
// as the shutdown handler and usbdTask do), reset the OTG core, wait for the
// host to see the unplug, then give the PHY to USB-Serial/JTAG.
bool usbPhyBootGuard() {
  bool wasOtg = REG_READ(RTC_CNTL_USB_CONF_REG) & (RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL);
  if (wasOtg) {
    if (REG_GET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_USB_CLK_EN)) {   // USB_WRAP is clocked: release D+/D-
      USB_WRAP.otg_conf.dp_pullup = 0;
      USB_WRAP.otg_conf.dm_pullup = 0;
      USB_WRAP.otg_conf.dp_pulldown = 0;
      USB_WRAP.otg_conf.dm_pulldown = 0;
      USB_WRAP.otg_conf.pad_pull_override = 1;
    }
    // USJ takes the pads with its pull-up off, so D+ stays low across the switch
    SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
    CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP | USB_SERIAL_JTAG_DM_PULLUP);
    CLEAR_PERI_REG_MASK(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL | RTC_CNTL_SW_USB_PHY_SEL);
    // Reset the stale OTG core and USB_WRAP to their power-on state (clock on, out
    // of reset, as after a cold boot; usb_new_phy resets them again when used)
    SET_PERI_REG_MASK(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_USB_CLK_EN);
    SET_PERI_REG_MASK(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_USB_RST);
    CLEAR_PERI_REG_MASK(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_USB_RST);
    esp_rom_delay_us(100000);   // the host needs a few ms of SE0 to register the unplug
  }
  phyToUsj();
  bootStateInit();
  return wasOtg;
}

// ---------------------------------------------------------------------------
// Boot state in RTC memory: survives esp_restart(), panics and watchdog resets
// (not power loss). Two one-shot reasons to keep USB networking off for a boot:
//  - maintenance: requested by the 1200-baud touch, the esptool reset sequence,
//    the `dfu` console command or the web UI. The console and flashing are then on
//    the USB-Serial/JTAG port, where every esptool version / the Arduino IDE / the
//    web flasher work as usual (their DTR/RTS reset enters the ROM). The next reset
//    (e.g. the one after flashing) brings USB networking back.
//    (Rebooting straight into the ROM with RTC_CNTL_FORCE_DOWNLOAD_BOOT was tried:
//    the bit stays set inside the ROM and the flasher stub of esptool 4.6, the one
//    the SDK ships, stops answering after it starts.)
//  - safe mode: the last SAFE_AFTER resets were crashes (panic / watchdog) that hit
//    before the unit had run HEALTHY_MS, so this boot keeps USB-Serial/JTAG.
// ---------------------------------------------------------------------------

static const uint32_t RTC_MAGIC = 0x55534231u;   // "USB1"
static const uint32_t SAFE_AFTER = 3;
static const uint32_t HEALTHY_MS = 120000;
struct UsbRtc {
  uint32_t magic, maint, fails, check;
};
RTC_NOINIT_ATTR static UsbRtc s_rtc;
static const char *s_paused = nullptr;   // "maintenance" / "safe_mode" while USB is held off this boot
static uint32_t s_prevFails = 0;         // crash count seen at boot (for the log)

static void rtcSeal() { s_rtc.check = s_rtc.magic ^ s_rtc.maint ^ s_rtc.fails ^ 0xA5A55A5Au; }
static bool rtcValid() { return s_rtc.magic == RTC_MAGIC && s_rtc.check == (s_rtc.magic ^ s_rtc.maint ^ s_rtc.fails ^ 0xA5A55A5Au); }

// Runs on every esp_restart(): a deliberate restart is not a crash. Also (USB on)
// detach from the host first so it sees an unplug, then hand the PHY to USJ.
static void usbShutdownHandler() {
  s_rtc.fails = 0;
  rtcSeal();
  if (s_phyActive) {
    USB_WRAP.otg_conf.dp_pullup = 0;
    USB_WRAP.otg_conf.dm_pullup = 0;
    USB_WRAP.otg_conf.dp_pulldown = 0;
    USB_WRAP.otg_conf.dm_pulldown = 0;
    USB_WRAP.otg_conf.pad_pull_override = 1;
    esp_rom_delay_us(30000);
  }
  phyToUsj();
}

static void bootStateInit() {
  esp_reset_reason_t r = esp_reset_reason();
  if (!rtcValid() || r == ESP_RST_POWERON) {
    memset(&s_rtc, 0, sizeof(s_rtc));
    s_rtc.magic = RTC_MAGIC;
  }
  bool crash = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
  s_rtc.fails = crash ? s_rtc.fails + 1 : 0;
  s_prevFails = s_rtc.fails;
  if (s_rtc.maint) {
    s_paused = "maintenance";
    s_rtc.maint = 0;
  } else if (s_rtc.fails >= SAFE_AFTER) {
    s_paused = "safe_mode";
    s_rtc.fails = 0;   // the next crash-free run (or a reboot) tries USB again
  }
  rtcSeal();
  esp_register_shutdown_handler(usbShutdownHandler);
}

// ---------------------------------------------------------------------------
// Console ring buffers (any task -> usbd task -> CDC, CDC -> usbd task -> loop)
// ---------------------------------------------------------------------------

struct Ring {
  uint8_t *buf = nullptr;
  size_t size = 0, head = 0, tail = 0;   // head/tail are running counters
  portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
  bool init(size_t n) {
    buf = (uint8_t *)heap_caps_malloc_prefer(n, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
    size = buf ? n : 0;
    return buf != nullptr;
  }
  // At most CHUNK bytes per call keeps the time spent with the spinlock held short.
  static const size_t CHUNK = 256;
  size_t put(const uint8_t *p, size_t n) {
    if (!buf) return 0;
    if (n > CHUNK) n = CHUNK;
    portENTER_CRITICAL_SAFE(&mux);
    size_t room = size - (head - tail);
    if (n > room) n = room;
    size_t at = head % size, first = size - at < n ? size - at : n;
    memcpy(buf + at, p, first);
    memcpy(buf, p + first, n - first);
    head += n;
    portEXIT_CRITICAL_SAFE(&mux);
    return n;
  }
  size_t get(uint8_t *p, size_t n) {
    if (!buf) return 0;
    if (n > CHUNK) n = CHUNK;
    portENTER_CRITICAL_SAFE(&mux);
    size_t have = head - tail;
    if (n > have) n = have;
    size_t at = tail % size, first = size - at < n ? size - at : n;
    memcpy(p, buf + at, first);
    memcpy(p + first, buf, n - first);
    tail += n;
    portEXIT_CRITICAL_SAFE(&mux);
    return n;
  }
  // put all of it or as much as fits, in CHUNK pieces
  size_t putAll(const uint8_t *p, size_t n) {
    size_t done = 0, k;
    while (done < n && (k = put(p + done, n - done)) > 0) done += k;
    return done;
  }
  // put all of it, discarding the oldest bytes to make room (the newest output wins)
  void putNewest(const uint8_t *p, size_t n) {
    if (!buf) return;
    if (n > size) {
      p += n - size;
      n = size;
    }
    while (n) {
      size_t k = n > CHUNK ? CHUNK : n;
      portENTER_CRITICAL_SAFE(&mux);
      size_t room = size - (head - tail);
      if (k > room) tail += k - room;
      size_t at = head % size, first = size - at < k ? size - at : k;
      memcpy(buf + at, p, first);
      memcpy(buf, p + first, k - first);
      head += k;
      portEXIT_CRITICAL_SAFE(&mux);
      p += k;
      n -= k;
    }
  }
  // total bytes taken out so far (changes while a reader drains the ring)
  size_t taken() {
    portENTER_CRITICAL_SAFE(&mux);
    size_t t = tail;
    portEXIT_CRITICAL_SAFE(&mux);
    return t;
  }
  int peek() {
    if (!buf) return -1;
    portENTER_CRITICAL_SAFE(&mux);
    int c = head != tail ? buf[tail % size] : -1;
    portEXIT_CRITICAL_SAFE(&mux);
    return c;
  }
  size_t count() {
    portENTER_CRITICAL_SAFE(&mux);
    size_t c = head - tail;
    portEXIT_CRITICAL_SAFE(&mux);
    return c;
  }
  size_t room() { return size - count(); }
};

static Ring s_conTx, s_conRx;
static volatile bool s_cdcDtr = false;
static uint32_t s_cdcBaud = 115200;
static uint8_t s_lineState = 0, s_lineStep = 0;

static void wakeFn(void *) { s_wakePending = false; }

// Wake the usbd task so service() runs. Never from the usbd task itself (its own
// queue could be full and it is the only reader) and at most one wake-up queued.
static void wakeUsbd() {
  if (!s_running || xTaskGetCurrentTaskHandle() == s_task) return;
  if (s_wakePending) return;
  s_wakePending = true;
  if (!usbd_defer_func(wakeFn, nullptr, false)) s_wakePending = false;
}

void consoleWrite(const char *s, size_t n) {
  if (!s_otgActive) {
    Serial.write((const uint8_t *)s, n);
    return;
  }
  // Terminal attached (DTR): drop what does not fit, the terminal is reading.
  // Otherwise nobody may be reading: keep the newest output, not a stale backlog.
  size_t done = s_conTx.putAll((const uint8_t *)s, n);
  if (done < n && !s_cdcDtr) s_conTx.putNewest((const uint8_t *)s + done, n - done);
  wakeUsbd();
}

// Stream over the TinyUSB CDC console. Writes from the loop task wait for room so
// long command output is not cut: up to 1 s while a terminal is attached (DTR),
// and without DTR as long as the host keeps reading (100 ms without progress =
// nobody reads, then the newest output replaces the oldest).
class UsbConsole : public Stream {
 public:
  int available() override { return (int)s_conRx.count(); }
  int read() override {
    uint8_t c;
    if (!s_conRx.get(&c, 1)) return -1;
    wakeUsbd();   // RX ring has room again: let the usbd task pull more from the CDC FIFO
    return c;
  }
  int peek() override { return s_conRx.peek(); }
  void flush() override {}
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *p, size_t n) override {
    size_t done = 0, taken = s_conTx.taken();
    uint32_t t0 = millis(), progressAt = t0;
    while (done < n) {
      done += s_conTx.putAll(p + done, n - done);
      wakeUsbd();
      if (done >= n || xTaskGetCurrentTaskHandle() == s_task) break;
      uint32_t now = millis();
      size_t t = s_conTx.taken();
      if (t != taken) {
        taken = t;
        progressAt = now;
      }
      if (s_cdcDtr ? now - t0 > 1000 : now - progressAt > 100) break;
      vTaskDelay(pdMS_TO_TICKS(2));
    }
    if (done < n && !s_cdcDtr) s_conTx.putNewest(p + done, n - done);
    return n;   // with DTR the rest is dropped; Print stops on a short write
  }
};
static UsbConsole s_usbConsole;

Stream &consoleStream() {
  if (s_otgActive) return s_usbConsole;
  return Serial;
}

// usbd task: ring -> CDC IN, CDC OUT -> ring. Output is sent whether or not DTR
// is set: many clients (pyserial with dtr=False, tools/console.py, hil.py) open
// the port without it. Only as much as the CDC FIFO has room for is moved, so a
// reader without DTR gets every byte; with nobody reading, the FIFO and then the
// ring fill up and consoleWrite keeps the newest output.
static void consolePump() {
  if (!tud_mounted()) return;
  uint8_t tmp[64];
  bool wrote = false;
  for (;;) {
    uint32_t room = tud_cdc_n_write_available(0);
    if (!room || !s_conTx.count()) break;
    size_t n = s_conTx.get(tmp, room < sizeof(tmp) ? room : sizeof(tmp));
    tud_cdc_n_write(0, tmp, n);
    wrote = true;
  }
  if (wrote) tud_cdc_n_write_flush(0);
  for (;;) {
    size_t room = s_conRx.room();
    if (!room || !tud_cdc_n_available(0)) break;
    uint32_t n = tud_cdc_n_read(0, tmp, room < sizeof(tmp) ? room : sizeof(tmp));
    if (!n) break;
    s_conRx.put(tmp, n);
  }
}

// ---------------------------------------------------------------------------
// TinyUSB callbacks (usbd task)
// ---------------------------------------------------------------------------

uint8_t const *tud_descriptor_device_cb(void) { return (uint8_t const *)&s_devDesc; }

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
  (void)index;
  return kConfigDesc;
}

uint8_t const *tud_descriptor_bos_cb(void) { return kBosDesc; }

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
  (void)langid;
  static const char hex[] = "0123456789ABCDEF";
  size_t n = 0;
  const char *s = nullptr;
  switch (index) {
    case STR_LANGID: s_str[1] = 0x0409; n = 1; break;
    case STR_MANUFACTURER: s = "HaLowRouter"; break;
    case STR_PRODUCT: s = "HaLowRouter"; break;
    case STR_SERIAL: s = s_serial; break;
    case STR_CDC: s = "HaLowRouter console"; break;
    case STR_NCM: s = "HaLowRouter USB network"; break;
    case STR_MAC:
      for (int i = 0; i < 6; i++) {
        s_str[1 + n++] = hex[tud_network_mac_address[i] >> 4];
        s_str[1 + n++] = hex[tud_network_mac_address[i] & 0xF];
      }
      break;
    default: return nullptr;
  }
  if (s) {
    while (s[n] && n < 32) { s_str[1 + n] = (uint8_t)s[n]; n++; }
  }
  s_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
  return s_str;
}

// Microsoft OS 2.0 descriptor set request (vendor request, wIndex 7)
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request) {
  if (stage != CONTROL_STAGE_SETUP) return true;
  if (request->bmRequestType_bit.type == TUSB_REQ_TYPE_VENDOR && request->bRequest == MS_OS_VENDOR_CODE &&
      request->wIndex == 7)
    return tud_control_xfer(rhport, request, (void *)(uintptr_t)kMsOs20Set, sizeof(kMsOs20Set));
  return false;
}

void tud_mount_cb(void) {   // after a bus reset and SET_CONFIGURATION
  s_mounted = true;
  s_suspended = false;
  s_awaitReenum = false;
}
void tud_umount_cb(void) { s_mounted = false; }
void tud_suspend_cb(bool remote_wakeup_en) { (void)remote_wakeup_en; s_suspended = true; }
void tud_resume_cb(void) { s_suspended = false; }

void tud_network_init_cb(void) {}

// One datagram from the host: copy it (freed by usbFreeRx when lwIP is done) and hand it to the
// stack, then ask for the next one. The copy goes to PSRAM (1.10.1): frames from a fast host queue in
// the tcpip thread's mailbox (64 of them) whenever it waits on a slower link (HaLow), and in internal
// RAM that backlog took all of it (seen: a routed 2.8 MB upload from a router into HaLow).
bool tud_network_recv_cb(const uint8_t *src, uint16_t size) {
  if (s_netif && size >= 14) {
    void *b = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!b) b = malloc(size);   // no PSRAM
    if (b) {
      memcpy(b, src, size);
      s_rxFrames = s_rxFrames + 1;
      esp_netif_receive(s_netif, b, size, b);   // frees b via usbFreeRx on every path
    } else {
      s_rxDrops = s_rxDrops + 1;
    }
  }
  tud_network_recv_renew();   // re-entrancy safe: the class loops instead of recursing
  return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg) {
  TxItem *it = (TxItem *)ref;
  memcpy(dst, it->data, arg);
  return arg;
}

// 1200-baud touch, or esptool's classic reset sequence (DTR/RTS):
// (DTR0,RTS1) -> [(1,1)] -> (1,0) -> (0,0). Repeated identical states are ignored
// (pyserial on Windows re-sends RTS with every DTR change).
void tud_cdc_line_state_cb(uint8_t itf, bool dtr, bool rts) {
  (void)itf;
  bool wasDtr = s_cdcDtr;
  s_cdcDtr = dtr;
  if (wasDtr && !dtr && s_cdcBaud == 1200) { s_maintRequest = true; return; }
  uint8_t st = (uint8_t)((dtr ? 2 : 0) | (rts ? 1 : 0));
  if (st == s_lineState) return;
  s_lineState = st;
  switch (st) {
    case 1: s_lineStep = 1; break;                          // EN low, IO0 high
    case 3: if (s_lineStep != 1) s_lineStep = 0; break;     // transient while swapping lines
    case 2: s_lineStep = s_lineStep == 1 ? 2 : 0; break;    // EN high, IO0 low
    case 0: if (s_lineStep == 2) s_maintRequest = true; s_lineStep = 0; break;
  }
}

void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const *coding) {
  (void)itf;
  s_cdcBaud = coding->bit_rate;
}

// ---------------------------------------------------------------------------
// esp_netif driver glue
// ---------------------------------------------------------------------------

static int s_drvTag;   // non-NULL driver handle for esp_netif

static void freeTx(TxItem *it) { heap_caps_free(it); }

static void flushTxQueue() {
  TxItem *it;
  while (s_txq && xQueueReceive(s_txq, &it, 0) == pdTRUE) {
    freeTx(it);
    s_txDrops = s_txDrops + 1;
  }
}

// tcpip thread: copy the frame (PSRAM preferred: only our own memcpy reads it) and queue it
static esp_err_t usbTransmit(void *h, void *buf, size_t len) {
  (void)h;
  if (!s_dataActive || !len || len > CFG_TUD_NET_MTU) {
    s_txDrops = s_txDrops + 1;
    return ESP_OK;
  }
  TxItem *it = (TxItem *)heap_caps_malloc_prefer(sizeof(TxItem) + len, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                 MALLOC_CAP_8BIT);
  if (!it) {
    s_txDrops = s_txDrops + 1;
    return ESP_OK;
  }
  it->len = (uint16_t)len;
  memcpy(it->data, buf, len);
  if (xQueueSend(s_txq, &it, 0) != pdTRUE) {
    freeTx(it);
    s_txDrops = s_txDrops + 1;
    return ESP_OK;
  }
  wakeUsbd();
  return ESP_OK;
}

static esp_err_t usbTransmitWrap(void *h, void *buf, size_t len, void *netstack_buf) {
  (void)netstack_buf;
  return usbTransmit(h, buf, len);
}

static void usbFreeRx(void *h, void *buf) {
  (void)h;
  free(buf);
}

// ---------------------------------------------------------------------------
// usbd task
// ---------------------------------------------------------------------------

// NCM IN path. The class packs queued datagrams into its NTBs and starts the next
// bulk IN transfer when the endpoint goes idle. ZLPs: at the pinned TinyUSB commit
// netd_xfer_cb() -> xmit_insert_required_zlp() sends a zero-length packet after
// every IN transfer that is a non-zero multiple of the 64-byte packet size, and
// the ZLP's own completion is handled (NULL NTB). Nothing to add here; see
// libraries/TinyUSB_HaLow/README.md before updating TinyUSB.
static void txPump(uint32_t now) {
  TxItem *it;
  while (xQueuePeek(s_txq, &it, 0) == pdTRUE) {
    if (!tud_network_can_xmit(it->len)) break;
    xQueueReceive(s_txq, &it, 0);
    tud_network_xmit(it, it->len);   // copies via tud_network_xmit_cb
    freeTx(it);
    s_txFrames = s_txFrames + 1;
    s_txProgressAt = now;
  }
}

static void rebootForFlashing() {
  logf("usb: rebooting with USB networking paused for one boot: console and flashing on the USB-Serial/JTAG port");
  consolePump();
  vTaskDelay(pdMS_TO_TICKS(50));
  s_rtc.maint = 1;
  rtcSeal();
  tud_disconnect();
  vTaskDelay(pdMS_TO_TICKS(100));
  tud_deinit(0);
  s_running = false;
  s_phyActive = false;
  if (s_phy) usb_del_phy(s_phy);
  s_phy = nullptr;
  netRestartRecord(RST_DFU);   // sys.last_restart "dfu": a deliberate restart, not an assert
  esp_restart();   // shutdown handler: PHY -> USJ
}

static void service() {
  uint32_t now = millis();
  if (s_maintRequest) rebootForFlashing();

  if (s_reconnectAt && (int32_t)(now - s_reconnectAt) >= 0) {
    s_reconnectAt = 0;
    tud_connect();
    s_txProgressAt = now;
  }

  bool da = !s_reconnectAt && !s_awaitReenum && tud_ready() && tud_network_data_active();
  s_dataActive = da;
  if (!da) {
    flushTxQueue();
    s_txProgressAt = now;
  } else {
    txPump(now);
    // Stall watchdog: frames waiting and the host has not taken an NTB for a while
    // (seen with other NCM devices as a stuck IN endpoint after many MB). Last
    // resort: drop off the bus and reconnect. Backs off (1 s .. 60 s) when it
    // repeats, e.g. a host that keeps the interface selected but stops reading.
    if (!uxQueueMessagesWaiting(s_txq)) {
      s_txProgressAt = now;
      if (s_stallMs > STALL_MS && now - s_lastStallAt > 120000) s_stallMs = STALL_MS;
    } else if (now - s_txProgressAt > s_stallMs) {
      s_stallResets = s_stallResets + 1;
      s_lastStallAt = now;
      logf("usb: transmit stalled for %u ms, reconnecting (reset #%u)", (unsigned)s_stallMs, (unsigned)s_stallResets);
      s_stallMs = s_stallMs * 4 > STALL_BACKOFF_MAX_MS ? STALL_BACKOFF_MAX_MS : s_stallMs * 4;
      tud_disconnect();
      s_awaitReenum = true;
      s_dataActive = false;
      flushTxQueue();
      s_reconnectAt = (now + RECONNECT_MS) | 1;
    }
  }
  consolePump();
}

static void usbdTask(void *) {
  // Detach USB-Serial/JTAG first so the host sees an unplug, not a glitch
  CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);
  SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
  s_otgActive = true;   // from here on log output goes to the CDC console buffer
  vTaskDelay(pdMS_TO_TICKS(300));

  usb_phy_config_t pc;
  memset(&pc, 0, sizeof(pc));
  pc.controller = USB_PHY_CTRL_OTG;
  pc.target = USB_PHY_TARGET_INT;
  pc.otg_mode = USB_OTG_MODE_DEVICE;
  pc.otg_speed = USB_PHY_SPEED_FULL;
  esp_err_t e = usb_new_phy(&pc, &s_phy);
  if (e != ESP_OK) {
    s_error = "usb_new_phy failed";
    phyToUsj();
    s_otgActive = false;
    logf("usb: usb_new_phy failed (%s); USB stays on USB-Serial/JTAG", esp_err_to_name(e));
    s_task = nullptr;
    vTaskDelete(nullptr);
    return;
  }
  s_phyActive = true;
  // USJ is now routed away from the pads: restore its defaults
  CLEAR_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_PAD_PULL_OVERRIDE);
  SET_PERI_REG_MASK(USB_SERIAL_JTAG_CONF0_REG, USB_SERIAL_JTAG_DP_PULLUP);

  tusb_rhport_init_t ri;
  memset(&ri, 0, sizeof(ri));
  ri.role = TUSB_ROLE_DEVICE;
  ri.speed = TUSB_SPEED_FULL;
  if (!tusb_init(0, &ri)) {   // allocates the OTG interrupt on this core; connects at the end
    s_error = "tusb_init failed";
    s_phyActive = false;
    usb_del_phy(s_phy);
    s_phy = nullptr;
    phyToUsj();
    s_otgActive = false;
    logf("usb: tusb_init failed; USB stays on USB-Serial/JTAG");
    s_task = nullptr;
    vTaskDelete(nullptr);
    return;
  }
  s_running = true;
  logf("usb: OTG device started (%04X:%04X), console moved to the new USB serial port", kUsbVid, kUsbPid);
  for (;;) {
    tud_task_ext(20, false);   // returns once the event queue is empty (or after 20 ms idle)
    service();
  }
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

static bool macIn(const uint8_t m[6], const uint8_t (*list)[6], int n) {
  for (int i = 0; i < n; i++)
    if (!memcmp(m, list[i], 6)) return true;
  return false;
}

// Host-side MAC (the one the host gives its USB network interface, NCM iMACAddress) and
// router-side MAC: both stable per board, unicast, and different from every other MAC of this
// unit and from each other.
//  - "lan": the universal BT MAC, so Linux / Android name the interface eth*, not usb*.
//  - "wan": the BT MAC made locally administered. Linux's usbnet names a point-to-point NCM
//    device with a locally administered MAC usbN on every kernel, so Android's EthernetService
//    (which claims eth\d) never takes the link over with its own DHCP client and default
//    route: the phone app (SegAP) owns it. If it collides with one of our MACs, bits 2-7 of the
//    first byte change (still locally administered, still unicast) until it does not.
// The router side: locally administered, from the STA MAC.
static void pickMacs() {
  uint8_t used[6][6];
  memset(used, 0, sizeof(used));
  esp_read_mac(used[0], ESP_MAC_WIFI_STA);
  esp_read_mac(used[1], ESP_MAC_WIFI_SOFTAP);
  esp_read_mac(used[2], ESP_MAC_ETH);
  esp_read_mac(used[3], ESP_MAC_BT);
  struct netif *hn = HLR_HALOW.netif();
  if (hn && hn->hwaddr_len == 6) memcpy(used[4], hn->hwaddr, 6);
  memcpy(s_hostMac, used[3], 6);
  if (cfg.usb.mode == USB_WAN) {
    uint8_t b0 = (uint8_t)((used[3][0] | 0x02) & 0xFE);
    s_hostMac[0] = b0;
    for (uint8_t k = 1; k < 64 && macIn(s_hostMac, used, 5); k++) s_hostMac[0] = (uint8_t)(b0 ^ (k << 2));
  } else if (s_hostMac[0] & 0x02) {
    logf("usb: note: host MAC %02X:%02X:%02X:%02X:%02X:%02X is locally administered", s_hostMac[0], s_hostMac[1],
         s_hostMac[2], s_hostMac[3], s_hostMac[4], s_hostMac[5]);
  }
  memcpy(used[5], s_hostMac, 6);   // before the router side is picked: it must differ from it too
  memcpy(s_devMac, used[0], 6);
  for (uint8_t k = 4; k < 64; k++) {
    s_devMac[0] = (uint8_t)(((used[0][0] | 0x02) & 0xFE) ^ (k << 2));
    if (!macIn(s_devMac, used, 6)) break;
  }
  memcpy(tud_network_mac_address, s_hostMac, 6);
}

// "wan" mode: the netif is up from the start, so a static uplink address is ours (status, the
// WAN address checks) like an Ethernet WAN's while no host is attached; its link stays down
// until the host selects the NCM data interface (linkCb). tcpip thread.
static void upCb(void *) {
  struct netif *n = usbnetNetif();
  if (n) netif_set_up(n);
}

void usbnetBegin() {
  if (s_prevFails) logf("usb: the last %u reset(s) were crashes", (unsigned)s_prevFails);
  if (cfg.usb.mode == USB_OFF || !configUsbModeAllowed(cfg.usb.mode)) return;   // (validation refuses the latter)
  bool wan = cfg.usb.mode == USB_WAN;
  if (s_paused) {
    if (!strcmp(s_paused, "maintenance"))
      logf("usb: maintenance boot: USB networking paused until the next reset; console and flashing on USB-Serial/JTAG");
    else
      logf("usb: safe mode: %u crashes in a row, USB networking paused until the next reset; console on USB-Serial/JTAG",
           (unsigned)SAFE_AFTER);
    return;
  }

  pickMacs();
  uint8_t base[6];
  esp_read_mac(base, ESP_MAC_WIFI_STA);
  snprintf(s_serial, sizeof(s_serial), "%02X%02X%02X%02X%02X%02X", base[0], base[1], base[2], base[3], base[4], base[5]);
  memset(&s_devDesc, 0, sizeof(s_devDesc));
  s_devDesc.bLength = sizeof(tusb_desc_device_t);
  s_devDesc.bDescriptorType = TUSB_DESC_DEVICE;
  s_devDesc.bcdUSB = 0x0201;   // 2.01: the host asks for the BOS descriptor
  s_devDesc.bDeviceClass = TUSB_CLASS_MISC;   // IAD composite
  s_devDesc.bDeviceSubClass = MISC_SUBCLASS_COMMON;
  s_devDesc.bDeviceProtocol = MISC_PROTOCOL_IAD;
  s_devDesc.bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE;
  s_devDesc.idVendor = kUsbVid;
  s_devDesc.idProduct = kUsbPid;
  s_devDesc.bcdDevice = fwBcd();
  s_devDesc.iManufacturer = STR_MANUFACTURER;
  s_devDesc.iProduct = STR_PRODUCT;
  s_devDesc.iSerialNumber = STR_SERIAL;
  s_devDesc.bNumConfigurations = 1;

  s_txq = xQueueCreate(TX_QUEUE_LEN, sizeof(TxItem *));
  if (!s_txq || !s_conTx.init(8192) || !s_conRx.init(4096)) {
    s_error = "out of memory";
    logf("usb: out of memory, USB networking not started");
    return;
  }

  // lwIP interface: Ethernet netstack, our own driver, brought up/down by usbnetLoop().
  //  - "lan": the static router address (gw = itself), no DHCP client.
  //  - "wan": the static uplink address of wan.ifs.usb (gw = the USB host, our router), or
  //    0.0.0.0 and lwIP's own DHCP client, started on the first link-up (linkCb). esp_netif's
  //    DHCP client is not used: the netif has no IP events of its own and is driven by the
  //    link of the USB host, not by esp_netif's connected / disconnected actions.
  static esp_netif_ip_info_t ipInfo;
  const UlAddr &ua = cfg.ul.ifs[wanIdx(WAN_USB)];
  if (!wan) {
    ipInfo.ip.addr = (uint32_t)cfg.usb.lan.ip;
    ipInfo.gw.addr = (uint32_t)cfg.usb.lan.ip;
    ipInfo.netmask.addr = (uint32_t)cfg.usb.lan.mask;
  } else if (!ua.dhcp) {
    ipInfo.ip.addr = ua.ip;
    ipInfo.gw.addr = ua.gw;
    ipInfo.netmask.addr = ua.mask;
  } else {
    ipInfo.ip.addr = ipInfo.gw.addr = ipInfo.netmask.addr = 0;
  }
  esp_netif_inherent_config_t base_cfg;
  memset(&base_cfg, 0, sizeof(base_cfg));
  base_cfg.flags = (esp_netif_flags_t)ESP_NETIF_DEFAULT_ARP_FLAGS;
  memcpy(base_cfg.mac, s_devMac, 6);
  base_cfg.ip_info = &ipInfo;
  // IP events: esp_netif's lwIP status callback posts get_ip_event whenever the netif's IPv4
  // address differs from what esp_netif recorded, with no check for 0. In "lan" mode the
  // address never changes, so 0 (no event, as the Wi-Fi AP default config) never fires. In
  // "wan" mode a DHCP lease does change it, and 0 is IP_EVENT_STA_GOT_IP: the Wi-Fi driver's
  // default handler would take a USB lease for the Wi-Fi client's and tell the driver the
  // station has an address. The PPP ids are never used otherwise (no PPP here), and Arduino's
  // Network layer drops them for a netif it does not know.
  base_cfg.get_ip_event = wan ? IP_EVENT_PPP_GOT_IP : 0;
  base_cfg.lost_ip_event = wan ? IP_EVENT_PPP_LOST_IP : 0;
  base_cfg.if_key = "USB_NCM";
  base_cfg.if_desc = "usb";
  // esp_netif makes the up interface with the highest route_prio lwIP's default whenever one
  // changes state (defaults: STA 100, ETH 50, PPP 20, AP 10). "lan": 5, never the default.
  // "wan": 30, above the Wi-Fi AP (which would otherwise take the default when it starts) and
  // below the other uplinks; the routing pass (netmgr applyRoutingCb, every 2 s) decides anyway.
  base_cfg.route_prio = wan ? 30 : 5;
  esp_netif_driver_ifconfig_t drv;
  memset(&drv, 0, sizeof(drv));
  drv.handle = &s_drvTag;
  drv.transmit = usbTransmit;
  drv.transmit_wrap = usbTransmitWrap;
  drv.driver_free_rx_buffer = usbFreeRx;
  esp_netif_config_t nc;
  memset(&nc, 0, sizeof(nc));
  nc.base = &base_cfg;
  nc.driver = &drv;
  nc.stack = ESP_NETIF_NETSTACK_DEFAULT_ETH;
  s_netif = esp_netif_new(&nc);
  if (!s_netif) {
    s_error = "esp_netif_new failed";
    logf("usb: esp_netif_new failed, USB networking not started");
    return;
  }
  esp_netif_action_start(s_netif, nullptr, 0, nullptr);

  char what[64];
  if (!wan)
    snprintf(what, sizeof(what), "LAN %s/%s", cfg.usb.lan.ip.toString().c_str(), cfg.usb.lan.mask.toString().c_str());
  else if (!ua.dhcp)
    snprintf(what, sizeof(what), "uplink %s/%s gw %s", IPAddress(ua.ip).toString().c_str(),
             IPAddress(ua.mask).toString().c_str(), IPAddress(ua.gw).toString().c_str());
  else
    strlcpy(what, "uplink, DHCP client", sizeof(what));
  logf("usb: %s, router MAC %02X:%02X:%02X:%02X:%02X:%02X, host MAC %02X:%02X:%02X:%02X:%02X:%02X", what, s_devMac[0],
       s_devMac[1], s_devMac[2], s_devMac[3], s_devMac[4], s_devMac[5], s_hostMac[0], s_hostMac[1], s_hostMac[2],
       s_hostMac[3], s_hostMac[4], s_hostMac[5]);
  if (wan) tcpip_callback(upCb, nullptr);
  logf("usb: switching the USB port to OTG; console continues on the new USB serial port");
  delay(50);   // let the line above reach the USB-Serial/JTAG console
  if (xTaskCreatePinnedToCore(usbdTask, "usbd", 4096, nullptr, 10, &s_task, 1) != pdPASS) {
    s_error = "task create failed";
    s_task = nullptr;
    logf("usb: could not create the usbd task");
  }
}

// lwIP link state, applied in the tcpip thread.
// "wan" mode keeps the netif up when the host goes (only its link drops), so a static address,
// or a DHCP lease still valid, survives an unplug or the stall watchdog's re-enumeration. The
// DHCP client starts on the first link-up and stays: lwIP's netif_set_link_up then re-checks
// the lease itself (dhcp_network_changed: a quick re-request of the old address).
static void linkCb(void *arg) {
  struct netif *n = usbnetNetif();
  if (!n) return;
  bool wan = cfg.usb.mode == USB_WAN;
  if (arg) {
    netif_set_up(n);
    netif_set_link_up(n);
    if (wan && cfg.ul.ifs[wanIdx(WAN_USB)].dhcp && !s_dhcpStarted) {
#if LWIP_NETIF_HOSTNAME
      n->hostname = cfg.sys.hostname;   // DHCP option 12: the USB host lists us by name (cfg lives forever)
#endif
      err_t e = dhcp_start(n);
      s_dhcpStarted = e == ERR_OK;
      if (e != ERR_OK) logf("usb: uplink DHCP client did not start (lwIP error %d); retried at the next link-up", (int)e);
    }
  } else {
    netif_set_link_down(n);
    if (!wan) netif_set_down(n);
  }
}

// "wan" mode, loop task: a new or lost uplink address (DHCP lease, or the static one once the
// netif is up). esp_netif posts no event the firmware listens to for this netif, so it is polled;
// the routing pass moves the default route and the DNS, the uplink engine re-judges the uplink.
static void uplinkAddrCheck() {
  uint32_t ip, mask, gw;
  if (!usbnetUplinkAddr(ip, mask, gw) || (ip == s_ulIp && gw == s_ulGw)) return;
  s_ulIp = ip;
  s_ulGw = gw;
  if (ip) logf("usb: uplink got %s gw %s", IPAddress(ip).toString().c_str(), IPAddress(gw).toString().c_str());
  else logf("usb: uplink lost address");
  netScheduleRouting();
  uplinksKick();
}

void usbnetLoop() {
  if (s_rtc.fails && millis() > HEALTHY_MS) {   // ran long enough: earlier crashes no longer count
    s_rtc.fails = 0;
    rtcSeal();
  }
  if (!s_netif) return;
  bool want = s_dataActive;
  if (want != s_linkApplied) {
    s_linkApplied = want;
    tcpip_callback(linkCb, want ? (void *)1 : nullptr);
    logf("usb: host %s", want ? "connected, link up" : "gone, link down");
    netUsbLinkChanged(want);
  }
  if (cfg.usb.mode == USB_WAN) uplinkAddrCheck();
}

bool usbnetActive() { return s_otgActive; }
const char *usbnetPaused() { return s_paused; }
const char *usbnetError() { return s_error; }

bool usbnetRequestFlashMode() {
  if (!s_running || !s_task) return false;
  s_maintRequest = true;
  wakeUsbd();
  return true;
}
bool usbnetLinkUp() { return s_linkApplied; }
struct netif *usbnetNetif() { return s_netif ? (struct netif *)esp_netif_get_netif_impl(s_netif) : nullptr; }

bool usbnetUplinkAddr(uint32_t &ip, uint32_t &mask, uint32_t &gw) {
  ip = mask = gw = 0;
  struct netif *n = usbnetNetif();
  if (!n) return false;
  if (netif_is_up(n) && (ip = ip4_addr_get_u32(netif_ip4_addr(n))) != 0) {
    mask = ip4_addr_get_u32(netif_ip4_netmask(n));
    gw = ip4_addr_get_u32(netif_ip4_gw(n));
  }
  return true;
}

bool usbnetHostMac(uint8_t mac[6]) {
  if (!s_netif) return false;
  memcpy(mac, s_hostMac, 6);
  return true;
}

void usbnetGetStatus(UsbNetStatus &st) {
  memset(&st, 0, sizeof(st));
  st.started = s_running;
  st.mounted = s_mounted && s_running;
  st.suspended = s_suspended && s_running;
  st.dataActive = s_dataActive;
  st.linkUp = s_linkApplied;
  memcpy(st.mac, s_devMac, 6);
  memcpy(st.hostMac, s_hostMac, 6);
  st.rxFrames = s_rxFrames;
  st.txFrames = s_txFrames;
  st.rxDrops = s_rxDrops;
  st.txDrops = s_txDrops;
  st.stallResets = s_stallResets;
  st.error = s_error;
  st.paused = s_paused;
}
