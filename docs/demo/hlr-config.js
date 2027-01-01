/*
 * HaLowRouter web UI demo: configuration model.
 *
 * This is a port of firmware/HaLowRouter/config.cpp (firmware 1.9.0) to browser JavaScript, so the
 * static demo accepts and rejects settings exactly like a real unit: factory defaults
 * (configDefaults), GET /api/config (configToJson), POST /api/config (configParse + validate, with
 * the same error messages) and the boot-time repair that sets sys.config_warning (configLoad /
 * configRepair). The JSON is parsed by a small cJSON work-alike, so quirks such as case-insensitive
 * section names, first-wins duplicate keys and ignored trailing text behave as on the device.
 *
 * KEEP IN SYNC with config.cpp / config.h / board.h whenever a default, a limit or a message changes.
 *
 * API (window.HLR):
 *   defaults(board, backend)     factory-default config, as GET /api/config?export=1 after a reset
 *   sampleConfig(board, world)   the demo's starting config (tools/mock_server.py sample world;
 *                                world "phone": the RC32 with a phone as its router, as --usb-wan)
 *   publicConfig(cfg)            GET /api/config            (secrets "" with their *_set flags)
 *   exportConfig(cfg)            GET /api/config?export=1   (everything)
 *   applyConfig(cfg, body, board, backend)  POST /api/config -> {ok:true, cfg} | {ok:false, status:400, error}
 *   configWarning(cfg, board, backend)      sys.config_warning a unit would show booting this config ('' if valid)
 *   loadSavedConfig(text, board, backend)   configLoad(): {cfg, warning} for a saved JSON text (repairs it)
 *   wanIf(cfg)                   the configured primary uplink: 'eth' | 'wifi' | 'halow' | 'usb' | 'none' (configWanIf)
 *   uplinks(cfg)                 the configured uplinks in wan.order (configUplinks)
 *   halowBases(cfg)              how many BSSIDs halow.bases lists (configHalowBases)
 *   halowDefaultCreds(cfg)       the HaLow SSID or password is the factory one (configHalowDefaultCreds)
 *   usbDefaultThird(mac)         N of a unit's default USB LAN 192.168.N.0/24 (configUsbThirdForMac)
 *   sampleMac(board)             the demo unit's factory MAC (ESP_MAC_WIFI_STA)
 *   baseWdMinMinutes(cfg)        the shortest WAN watchdog other than off with BASEs listed (configBaseWdMinMinutes)
 *   loraChip(board)              'LR2021' (rc32) or 'SX1262' (xiao)
 *   loraRf(cfg, board, chan)     the radio settings lora.mode uses (lora.cpp loraRf); chan = HaLow channel
 *                                {centre, width} in kHz for the 902-928 MHz band-edge choice, or null
 *   loraRegion(code), loraMaxDbm(region, freqKhz, bwHz)  the LoRa frequency plan (lora.cpp kRegions)
 * LoRa validation (loraValidate) and its repair step are ported from lora.cpp: KEEP IN SYNC too.
 * board is 'rc32' (all features) or 'xiao' (HaLow off/sta, US/CA/AU, no 2.4 GHz Wi-Fi, no Ethernet,
 * USB LAN). backend is the HaLow backend: 'heltec' (default; up to 4 uplinks, USB uplink allowed) or 'morse'
 * (HaLow off/sta, one uplink, no USB uplink); the XIAO always runs 'morse'.
 */
(function () {
  'use strict';
  var HLR = window.HLR = window.HLR || {};

  var MAX_PORT_FORWARDS = 16;
  var MAX_WIFI_BLOCKED = 32;   // wifi.blocked entries (1.11)
  var MAX_REMOTE_FROM = 8;   // sys.remote_admin_from entries (1.10)
  var HLR_BASES = 4;   // BASEs a HaLow client can list (halow.bases)
  var HALOW_DEFAULT_SSID = 'HaLowRouter', HALOW_DEFAULT_PASS = 'halowrouter';   // the factory HaLow network
  var WIFI_MAX_CHANNEL = 11;   // no Wi-Fi country set: the driver's world-safe default allows 1-11
  // sample factory MACs (ESP_MAC_WIFI_STA, as hlr-status.js): the hostname / AP SSID suffix and the USB subnet
  var SAMPLE_MAC = { rc32: '2A:84:85:9D:DD:C4', xiao: '2A:84:85:6A:5E:10' };
  var MAC_SUFFIX = { rc32: 'DDC4', xiao: '5E10' };   // last two bytes of SAMPLE_MAC

  // Morse regulatory database (libraries/wifi-halow/src/mmregdb.c): S1G channel numbers per
  // bandwidth. AU is the board package's default list (s1g_channel_list_au_80211_2020).
  var REGDB = {
    AU: { 1: [27, 29, 31, 33, 35, 37, 39, 41, 43, 45, 47, 49, 51], 2: [30, 34, 38, 42, 46, 50], 4: [32, 40, 48], 8: [44] },
    CA: { 1: odd(1, 51), 2: step(2, 50, 4), 4: step(8, 48, 8), 8: [12, 28, 44] },
    EU: { 1: [1, 3, 5, 7, 9], 2: [2, 6] },
    GB: { 1: [1, 3, 5, 7, 9, 33, 35], 2: [2, 6] },
    IN: { 1: [5, 7, 9] },
    JP: { 1: [9, 13, 15, 17, 19, 21], 2: [2, 4, 6, 8], 4: [36, 38] },
    KR: { 1: [1, 3, 5, 7, 9, 11, 18, 20, 22, 24], 2: [2, 6, 10, 19, 23], 4: [8] },
    NZ: { 1: [27, 29, 31, 33, 35, 37, 39, 41, 43, 45, 47, 49, 51], 2: [30, 34, 38, 42, 46, 50], 4: [32, 40, 48], 8: [44] },
    US: { 1: odd(1, 51), 2: step(2, 50, 4), 4: step(8, 48, 8), 8: [12, 28, 44] }
  };
  function step(a, b, s) { var r = []; for (var i = a; i <= b; i += s) r.push(i); return r; }
  function odd(a, b) { return step(a, b, 2); }

  // ---- board capabilities (config.cpp: configHalowModeAllowed / configBoardRegions / ...) ----

  function boardOf(b) { return b === 'xiao' ? 'xiao' : 'rc32'; }
  function backendOf(board, backend) { return board === 'xiao' || backend === 'morse' ? 'morse' : 'heltec'; }
  function halowModeAllowed(backend, m) { return backend === 'morse' ? (m === 'off' || m === 'sta') : true; }
  function maxUplinks(backend) { return backend === 'morse' ? 1 : 4; }   // configMaxUplinks (WAN_IF_COUNT on Heltec)
  // configUsbModeAllowed: the USB uplink (usb.mode "wan") is a Heltec-backend feature. On Morse it would be a
  // second uplink of one-uplink firmware (the XIAO's HaLow station) with nothing left to route to.
  function usbModeAllowed(backend, m) { return m !== 'wan' || backend !== 'morse'; }
  function meshGwMax(backend) { return backend === 'morse' ? 0 : 4; }   // configMeshGwMax
  var XIAO_REGIONS = ['US', 'CA', 'AU'];
  function regionAllowed(board, r) { return board !== 'xiao' || XIAO_REGIONS.indexOf(r) >= 0; }
  function boardHasWifi(board) { return board !== 'xiao'; }
  function boardHasEth(board) { return board !== 'xiao'; }

  // ---- LoRa (lora.cpp: kRegions, kMcPresets, flrcBwKhz, loraRf, loraValidate) ----
  // The RC32 carries an LR2021 (LoRa + FLRC), the XIAO an SX1262 (LoRa only).
  function loraChip(board) { return board === 'xiao' ? 'SX1262' : 'LR2021'; }
  // code: [loKhz, hiKhz, defKhz, maxDbm, hpLoKhz, hpHiKhz, hpMaxDbm]
  var LORA_REGIONS = {
    US: [902000, 928000, 925000, 22, 0, 0, 0], CA: [902000, 928000, 925000, 22, 0, 0, 0],
    AU: [915000, 928000, 925000, 22, 0, 0, 0], NZ: [915000, 928000, 925000, 22, 0, 0, 0],
    EU: [863000, 870000, 869525, 14, 869400, 869650, 22], GB: [863000, 870000, 869525, 14, 869400, 869650, 22],
    IN: [865000, 867000, 866000, 22, 0, 0, 0], JP: [920600, 923400, 922000, 13, 0, 0, 0], KR: [920900, 923300, 922100, 14, 0, 0, 0]
  };
  // MeshCore radio presets: [freqKhz, bwHz, sf, cr, name]
  var MC_PRESETS = {
    US: [910525, 62500, 7, 5, 'MeshCore USA/Canada'], CA: [910525, 62500, 7, 5, 'MeshCore USA/Canada'],
    EU: [869618, 62500, 8, 8, 'MeshCore EU/UK (narrow)'], GB: [869618, 62500, 8, 8, 'MeshCore EU/UK (narrow)'],
    AU: [915800, 250000, 10, 5, 'MeshCore Australia'], NZ: [917375, 250000, 11, 5, 'MeshCore New Zealand'],
    IN: [866000, 250000, 10, 5, 'IN (no MeshCore preset)'], JP: [922000, 125000, 10, 5, 'JP (no MeshCore preset)'],
    KR: [922100, 125000, 10, 5, 'KR (no MeshCore preset)']
  };
  function loraRegion(code) {
    var r = Object.prototype.hasOwnProperty.call(LORA_REGIONS, code) ? LORA_REGIONS[code] : null;
    return r && { lo: r[0], hi: r[1], def: r[2], max: r[3], hpLo: r[4], hpHi: r[5], hpMax: r[6] };
  }
  function flrcBwKhz(kbps) {
    return { 260: 444, 325: 444, 520: 769, 650: 888, 1040: 1333, 1300: 1333, 2080: 2222, 2600: 2666 }[kbps] || 0;
  }
  function loraMaxDbm(r, f, bwHz) {   // the higher limit of a sub-band only when the whole signal is inside it
    var half = Math.floor((Math.floor(bwHz / 2) + 999) / 1000);
    return r.hpLo && f >= r.hpLo + half && f + half <= r.hpHi ? r.hpMax : r.max;
  }
  function khzStr(hz) { return hz % 1000 ? (hz / 1000).toFixed(1) : String(hz / 1000); }
  // The radio settings the current lora.mode uses. chan: {centre, width} (kHz) of the HaLow channel,
  // or null (not known here: the 902-928 MHz automatic frequency then falls back to the default,
  // which validates the same way as either band edge).
  function loraRf(c, board, chan) {
    var l = c.lora, r = loraRegion(c.halow.region);
    var rf = { mode: l.mode, flrc: false, freqKhz: 0, bwHz: 0, sf: 0, cr: 0, flrcKbps: 0, dbm: l.tx_dbm, syncWord: l.sync_word, preset: '' };
    if (l.mode === 'meshcore') {
      var p = Object.prototype.hasOwnProperty.call(MC_PRESETS, c.halow.region) ? MC_PRESETS[c.halow.region] : null;
      var m = l.meshcore, mbw = Math.round(m.bw_khz * 1000);
      rf.syncWord = 0x12;
      rf.freqKhz = m.freq_khz ? m.freq_khz : p ? p[0] : 0;
      rf.bwHz = mbw ? mbw : p ? p[1] : 125000;
      rf.sf = m.sf ? m.sf : p ? p[2] : 10;
      rf.cr = m.cr ? m.cr : p ? p[3] : 5;
      if (p && !(m.freq_khz && mbw && m.sf && m.cr)) rf.preset = p[4];
      rf.ok = !!(rf.freqKhz && r);
      return rf;
    }
    if (l.mode === 'link' && (l.link.modem === 'flrc' || (l.link.modem === 'auto' && board !== 'xiao'))) {
      rf.flrc = true;
      rf.flrcKbps = l.link.flrc_kbps;
      rf.bwHz = flrcBwKhz(l.link.flrc_kbps) * 1000;
    } else {
      rf.bwHz = l.bw_khz * 1000;
      rf.sf = l.sf;
      rf.cr = l.cr;
    }
    rf.ok = !!r;
    if (l.freq_khz) { rf.freqKhz = l.freq_khz; return rf; }
    if (!r) { rf.ok = false; return rf; }
    if (r.hi === 928000 && chan) {
      var half = Math.floor(rf.bwHz / 2000) + 100, lo = r.lo + half, hi = r.hi - half;
      rf.freqKhz = chan.centre - lo > hi - chan.centre ? lo : hi;
    } else {
      rf.freqKhz = l.mode === 'link' ? (r.hpLo ? 868300 : r.def) : r.def;
    }
    return rf;
  }
  // GPIOs LoRa may not use: RC32 the Ethernet set; XIAO the Seeed HaLow module's control pins
  // (RESET_N 1, WAKE 2, IRQ 3, CS 4, BUSY 5), BOOT 0, USB 19/20, flash/PSRAM 26-37
  var LORA_RESERVED = {
    rc32: [[0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37],
           'HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37'],
    xiao: [[0, 1, 4, 3, 2, 5, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37],
           'HaLow module control pins, BOOT 0, USB 19/20, flash/PSRAM 26-37']
  };
  var XIAO_SPI = { sck: 7, mosi: 9, miso: 8 };   // the HaLow module's bus (CONFIG_MM_SPI_*)
  function loraValidate(c, board) {
    var l = c.lora, e = c.eth, i, j;
    if (!l.enabled) return '';
    var r = loraRegion(c.halow.region);
    if (!r) return 'LoRa has no frequency plan for HaLow region ' + c.halow.region;
    var rf = loraRf(c, board, null);
    if (l.mode !== 'meshcore' && !rf.flrc && l.bw_khz !== 125 && l.bw_khz !== 250 && l.bw_khz !== 500) return 'LoRa bandwidth must be 125, 250 or 500 kHz';
    if (l.mode === 'link') {
      if (board === 'xiao' && l.link.modem === 'flrc') return 'the SX1262 has no FLRC modem: lora.link.modem must be lora (or auto)';
      if (rf.flrc && !flrcBwKhz(l.link.flrc_kbps)) return 'lora.link.flrc_kbps must be 260, 325, 520, 650, 1040, 1300, 2080 or 2600';
      var kl = u8len(l.link.key);
      if (kl && kl < 8) return 'lora.link.key must be at least 8 characters (or empty: derived from the HaLow SSID and password)';
      if (!kl && !c.halow.pass) return 'the LoRa link needs a key (lora.link.key) when the HaLow network is open';
    }
    var what = rf.flrc ? 'FLRC' : 'LoRa', f = rf.freqKhz, half = Math.floor((Math.floor(rf.bwHz / 2) + 999) / 1000);
    if (f < r.lo + half || f > r.hi - half)
      return what + ' frequency ' + f + ' kHz is outside region ' + c.halow.region + ' (' + (r.lo + half) + '-' + (r.hi - half) +
             ' kHz at ' + khzStr(rf.bwHz) + ' kHz bandwidth)';
    var mx = loraMaxDbm(r, f, rf.bwHz);
    if (l.tx_dbm > mx) return 'LoRa TX power ' + l.tx_dbm + ' dBm is above the ' + mx + ' dBm limit for region ' + c.halow.region + ' at ' + f + ' kHz';
    var p = l.pins, res = LORA_RESERVED[board === 'xiao' ? 'xiao' : 'rc32'];
    if (board === 'xiao') {
      if (p.sck !== XIAO_SPI.sck || p.mosi !== XIAO_SPI.mosi || p.miso !== XIAO_SPI.miso)
        return "LoRa shares the HaLow module's SPI bus: its SCK/MOSI/MISO must be 7/9/8";
    } else if (l.irq_dio !== 7 && l.irq_dio !== 8 && l.irq_dio !== 11) {
      return 'LoRa IRQ DIO must be 7, 8 or 11 (the DIOs the Core2021 module breaks out)';
    }
    var pins = [p.nss, p.rst, p.busy, p.irq, p.sck, p.mosi, p.miso, p.rxen];
    var pn = ['NSS', 'RESET', 'BUSY', 'IRQ', 'SCK', 'MOSI', 'MISO', 'RXEN'];
    for (i = 0; i < 8; i++) {
      var g = pins[i];
      if (i === 7 && g < 0) continue;   // no RF switch pin
      var bad = g < 0 || g > 48 || (g >= 22 && g <= 25);
      if (!(board === 'xiao' && i >= 4 && i <= 6) && res[0].indexOf(g) >= 0) bad = true;
      if (bad) return 'LoRa ' + pn[i] + ' pin ' + g + ' is reserved (' + res[1] + ') or invalid';
      for (j = 0; j < i; j++) if (g === pins[j]) return 'LoRa ' + pn[i] + ' and ' + pn[j] + ' use the same GPIO';
    }
    if (e.mode !== 'off' && e.chip === 'w5100')
      return 'LoRa cannot share the SPI bus with a W5100 (it never releases MISO): use a W5500, or turn Ethernet off';
    if (e.mode !== 'off') {
      var ep = e.pins;
      if (p.sck !== ep.sck || p.mosi !== ep.mosi || p.miso !== ep.miso)
        return 'LoRa shares the SPI bus with Ethernet: its SCK/MOSI/MISO must be the Ethernet ones (' + ep.sck + '/' + ep.mosi + '/' +
               ep.miso + ') while Ethernet is on';
      var eps = [ep.cs, ep.rst, ep['int']], en = ['CS', 'RST', 'INT'];
      for (i = 0; i < 4; i++)
        for (j = 0; j < 3; j++)
          if (eps[j] >= 0 && pins[i] === eps[j]) return 'LoRa ' + pn[i] + ' and Ethernet ' + en[j] + ' use the same GPIO ' + pins[i];
    }
    return '';
  }
  // ---- GPS (gps.cpp: kReserved, pinUser, gpsValidate) ----
  var GPS_BAUDS = [4800, 9600, 19200, 38400, 57600, 115200, 230400, 460800];
  var GPS_RESERVED = {
    rc32: LORA_RESERVED.rc32,
    xiao: [LORA_RESERVED.xiao[0].concat([7, 8, 9]), 'HaLow module pins, BOOT 0, USB 19/20, flash/PSRAM 26-37']
  };
  function gpsDefaults(board) {
    var x = board === 'xiao';
    return { enabled: !x, pins: { rx: 44, tx: -1, en: x ? -1 : 45 }, en_high: true, baud: 0, set_clock: true };
  }
  function batteryDefaults(board) {
    return board === 'xiao' ? { pin: -1, divider: 2, ctrl_pin: -1, ctrl_high: true } : { pin: 7, divider: 4.9, ctrl_pin: 15, ctrl_high: true };
  }
  function gpsPinUser(c, p) {
    var e = c.eth, l = c.lora, k;
    if (e.mode !== 'off') {
      var ep = e.pins, el = [ep.cs, ep.sck, ep.mosi, ep.miso, ep.rst, ep['int']];
      for (k = 0; k < el.length; k++) if (el[k] >= 0 && el[k] === p) return 'Ethernet';
    }
    if (l.enabled) {
      var lp = l.pins, ll = [lp.nss, lp.rst, lp.busy, lp.irq, lp.sck, lp.mosi, lp.miso, lp.rxen];
      for (k = 0; k < ll.length; k++) if (ll[k] >= 0 && ll[k] === p) return 'LoRa';
    }
    if (c.battery.pin >= 0 && (p === c.battery.pin || p === c.battery.ctrl_pin)) return 'the battery monitor';
    if (displayUsesPin(c, p)) return 'the display';
    return '';
  }
  function gpsValidate(c, board) {
    var g = c.gps, res = GPS_RESERVED[board === 'xiao' ? 'xiao' : 'rc32'];
    if (g.baud && GPS_BAUDS.indexOf(g.baud) < 0) return 'gps.baud must be 0 (find it), 4800, 9600, 19200, 38400, 57600, 115200, 230400 or 460800';
    if (!g.enabled) return '';
    if (g.pins.tx >= 0 && g.pins.rx < 0) return 'gps.pins.tx needs a fixed gps.pins.rx';
    var pins = [g.pins.rx, g.pins.tx, g.pins.en], pn = ['RX', 'TX', 'power enable'];
    for (var i = 0; i < 3; i++) {
      var p = pins[i];
      if (p < 0) continue;
      if (p > 48 || (p >= 22 && p <= 25) || res[0].indexOf(p) >= 0) return 'GPS ' + pn[i] + ' pin ' + p + ' is reserved (' + res[1] + ') or invalid';
      var u = gpsPinUser(c, p);
      if (u) return 'GPS ' + pn[i] + ' pin ' + p + ' is used by ' + u;
    }
    for (i = 0; i < 3; i++)
      for (var j = 0; j < i; j++)
        if (pins[i] >= 0 && pins[i] === pins[j]) return 'GPS ' + pn[i] + ' and ' + pn[j] + ' use the same GPIO';
    return '';
  }

  // ---- battery (battery.cpp: kAdcPins, pinUser, batteryValidate) ----
  var BAT_ADC = { rc32: [4, 5, 6, 16, 17, 2, 7, 15, 18], xiao: [6] };
  function batteryValidate(c, board) {
    var b = c.battery, pins = BAT_ADC[board === 'xiao' ? 'xiao' : 'rc32'];
    if (b.pin < 0) return '';
    if (pins.indexOf(b.pin) < 0) return 'battery.pin must be -1 (none) or an ADC header pin (' + pins.join(', ') + ')';
    var gpsUses = function (p) { var g = c.gps.pins; return c.gps.enabled && (p === g.rx || p === g.tx || p === g.en) ? 'GPS' : ''; };
    var ethLora = function (p) { var s = c.battery, d = c.display; c.battery = { pin: -1 }; c.display = null; var r = gpsPinUser(c, p); c.battery = s; c.display = d; return r; };
    var dispUses = function (p) { return displayUsesPin(c, p) ? 'the display' : ''; };
    var u = ethLora(b.pin) || gpsUses(b.pin) || dispUses(b.pin);
    if (u) return 'battery.pin ' + b.pin + ' is used by ' + u;
    var d = Math.round(b.divider * 100);
    if (d < 100 || d > 2000) return 'battery.divider must be 1.00-20.00';
    var cp = b.ctrl_pin;
    if (cp >= 0) {
      if (cp > 48 || (cp >= 22 && cp <= 25) || cp === 0 || cp === 19 || cp === 20 || (cp >= 26 && cp <= 37) || cp === b.pin)
        return 'battery.ctrl_pin ' + cp + ' is reserved or invalid';
      var cu = ethLora(cp) || gpsUses(cp) || dispUses(cp);
      if (cu) return 'battery.ctrl_pin ' + cp + ' is used by ' + cu;
    }
    return '';
  }

  // ---- RS-T108 display (display.cpp: kItems, displayDefaultPages, displayUsesPin, displayValidate) ----
  var DISPLAY_ITEMS = ['hostname', 'firmware', 'uptime', 'date_time', 'clock', 'temperature', 'cpu', 'cpu_cores', 'memory', 'psram',
    'mem_drops', 'last_restart', 'mac', 'wan', 'wan_ip', 'wan_gateway', 'wan_dns', 'wan_health', 'wan_switches', 'uplinks',
    'rate_wan', 'rate_halow', 'rate_wifi', 'rate_eth', 'rate_usb', 'total_wan', 'total_halow', 'total_wifi', 'total_eth', 'total_usb',
    'traffic', 'halow', 'halow_ssid', 'halow_channel', 'halow_ip', 'halow_signal', 'halow_bssid', 'halow_stations',
    'halow_station_list', 'halow_relay', 'halow_watchdog', 'wifi', 'wifi_ap', 'wifi_sta', 'wifi_clients', 'ethernet', 'eth_ip',
    'usb', 'usb_ip', 'clients', 'client_list', 'lans', 'nodes', 'network_devices', 'node_list', 'battery', 'battery_bar', 'gps',
    'gps_position', 'gps_altitude', 'gps_speed', 'gps_satellites', 'gps_time', 'lora', 'lora_stats', 'blank', 'line'];
  // display.cpp kItems as GET /api/display/items serves them: {id, group, desc, list}
  var DISPLAY_CATALOG = [{"id":"hostname","group":"System","desc":"Hostname","list":false},{"id":"firmware","group":"System","desc":"Firmware version and board","list":false},{"id":"uptime","group":"System","desc":"Time since boot","list":false},{"id":"date_time","group":"System","desc":"Local date and time (once NTP or GPS set the clock)","list":false},{"id":"clock","group":"System","desc":"Local time, with seconds","list":false},{"id":"temperature","group":"System","desc":"Chip temperature","list":false},{"id":"cpu","group":"System","desc":"CPU load (both cores) and clock","list":false},{"id":"cpu_cores","group":"System","desc":"CPU load of each core","list":false},{"id":"memory","group":"System","desc":"Internal RAM free and lowest since boot","list":false},{"id":"psram","group":"System","desc":"PSRAM free","list":false},{"id":"mem_drops","group":"System","desc":"HaLow packets dropped for low RAM (tx / rx)","list":false},{"id":"last_restart","group":"System","desc":"Cause of the last restart","list":false},{"id":"mac","group":"System","desc":"The unit's MAC address","list":false},{"id":"wan","group":"Internet / WAN","desc":"Active uplink, its address and state","list":false},{"id":"wan_ip","group":"Internet / WAN","desc":"WAN address and mask","list":false},{"id":"wan_gateway","group":"Internet / WAN","desc":"WAN gateway","list":false},{"id":"wan_dns","group":"Internet / WAN","desc":"Upstream DNS servers","list":false},{"id":"wan_health","group":"Internet / WAN","desc":"Uplink health and gateway / internet round trip","list":false},{"id":"wan_switches","group":"Internet / WAN","desc":"Uplink switches since boot and the last one","list":false},{"id":"uplinks","group":"Internet / WAN","desc":"Every uplink with its state (list)","list":true},{"id":"rate_wan","group":"Traffic","desc":"WAN traffic now (down / up)","list":false},{"id":"rate_halow","group":"Traffic","desc":"HaLow traffic now","list":false},{"id":"rate_wifi","group":"Traffic","desc":"Wi-Fi traffic now","list":false},{"id":"rate_eth","group":"Traffic","desc":"Ethernet traffic now","list":false},{"id":"rate_usb","group":"Traffic","desc":"USB network traffic now","list":false},{"id":"total_wan","group":"Traffic","desc":"WAN data since boot","list":false},{"id":"total_halow","group":"Traffic","desc":"HaLow data since boot","list":false},{"id":"total_wifi","group":"Traffic","desc":"Wi-Fi data since boot","list":false},{"id":"total_eth","group":"Traffic","desc":"Ethernet data since boot","list":false},{"id":"total_usb","group":"Traffic","desc":"USB network data since boot","list":false},{"id":"traffic","group":"Traffic","desc":"Every interface: rate and total (list)","list":true},{"id":"halow","group":"Wi-Fi HaLow","desc":"HaLow role and state","list":false},{"id":"halow_ssid","group":"Wi-Fi HaLow","desc":"HaLow network name","list":false},{"id":"halow_channel","group":"Wi-Fi HaLow","desc":"Frequency, bandwidth and region","list":false},{"id":"halow_ip","group":"Wi-Fi HaLow","desc":"HaLow address","list":false},{"id":"halow_signal","group":"Wi-Fi HaLow","desc":"Signal and noise (station)","list":false},{"id":"halow_bssid","group":"Wi-Fi HaLow","desc":"Access point the station uses","list":false},{"id":"halow_stations","group":"Wi-Fi HaLow","desc":"Number of connected stations (access point)","list":false},{"id":"halow_station_list","group":"Wi-Fi HaLow","desc":"Every connected station with its signal (list)","list":true},{"id":"halow_relay","group":"Wi-Fi HaLow","desc":"Station-to-station relay counters","list":false},{"id":"halow_watchdog","group":"Wi-Fi HaLow","desc":"Link watchdog counters (station)","list":false},{"id":"wifi","group":"Wi-Fi 2.4 GHz","desc":"Wi-Fi role, access point clients and station signal","list":false},{"id":"wifi_ap","group":"Wi-Fi 2.4 GHz","desc":"Access point name and channel","list":false},{"id":"wifi_sta","group":"Wi-Fi 2.4 GHz","desc":"Network the station uses and its signal","list":false},{"id":"wifi_clients","group":"Wi-Fi 2.4 GHz","desc":"Number of Wi-Fi clients","list":false},{"id":"ethernet","group":"Ethernet / USB","desc":"Ethernet role, cable link, speed and duplex","list":false},{"id":"eth_ip","group":"Ethernet / USB","desc":"Ethernet address","list":false},{"id":"usb","group":"Ethernet / USB","desc":"USB networking role, link and address","list":false},{"id":"usb_ip","group":"Ethernet / USB","desc":"USB networking address","list":false},{"id":"clients","group":"Clients and network","desc":"Number of devices with a lease from this unit","list":false},{"id":"client_list","group":"Clients and network","desc":"Every device with a lease: address, LAN, name (list)","list":true},{"id":"lans","group":"Clients and network","desc":"Every LAN with its address (list)","list":true},{"id":"nodes","group":"Clients and network","desc":"Number of routers (HaLowRouter units) in the network","list":false},{"id":"network_devices","group":"Clients and network","desc":"Number of devices on the whole network (all units)","list":false},{"id":"node_list","group":"Clients and network","desc":"Every router in the network, this one first (list)","list":true},{"id":"battery","group":"Battery and GPS","desc":"Battery voltage and charge","list":false},{"id":"battery_bar","group":"Battery and GPS","desc":"Battery charge as a bar","list":false},{"id":"gps","group":"Battery and GPS","desc":"GPS state, fix and satellites","list":false},{"id":"gps_position","group":"Battery and GPS","desc":"Latitude, longitude","list":false},{"id":"gps_altitude","group":"Battery and GPS","desc":"Altitude","list":false},{"id":"gps_speed","group":"Battery and GPS","desc":"Speed and heading","list":false},{"id":"gps_satellites","group":"Battery and GPS","desc":"Satellites used and in view","list":false},{"id":"gps_time","group":"Battery and GPS","desc":"GPS time (UTC)","list":false},{"id":"lora","group":"LoRa","desc":"LoRa state, chip and modem","list":false},{"id":"lora_stats","group":"LoRa","desc":"LoRa packets and last signal","list":false},{"id":"blank","group":"Layout","desc":"An empty row","list":false},{"id":"line","group":"Layout","desc":"A horizontal line","list":false}];
  var MAX_DISPLAY_PAGES = 8, MAX_DISPLAY_ITEMS = 16, DISPLAY_TITLE_MAX = 15;
  function displayPage(title, items) { return { title: title, size: 1, labels: true, items: items.slice() }; }
  function displayDefaults() {
    return { enabled: false, flip: false, brightness: 80, sleep_s: 0, page_s: 8, refresh_s: 5, spi_mhz: 8,
             pins: { sck: 17, mosi: 38, cs: 39, dc: 16, rst: 4, en: 6, bl: 5 },
             pages: [displayPage('', ['wan', 'halow', 'ethernet', 'wifi', 'usb', 'clients', 'nodes', 'battery', 'gps', 'cpu', 'memory', 'uptime', 'date_time']),
                     displayPage('HaLow', ['halow', 'halow_ssid', 'halow_channel', 'halow_ip', 'halow_signal', 'halow_stations', 'halow_station_list']),
                     displayPage('Clients', ['clients', 'client_list']),
                     displayPage('Traffic', ['rate_wan', 'total_wan', 'line', 'traffic']),
                     displayPage('Network', ['uplinks', 'line', 'lans', 'nodes', 'node_list'])] };
  }
  function displayPins(d) { var p = d.pins; return [p.sck, p.mosi, p.cs, p.dc, p.rst, p.en, p.bl]; }
  function displayUsesPin(c, p) { return !!c.display && c.display.enabled && p >= 0 && displayPins(c.display).indexOf(p) >= 0; }
  function displayValidate(c, board) {
    var d = c.display;
    if (!d || !d.enabled) return '';
    if (board === 'xiao') return 'This board has no display connector (the HaLow module uses its free GPIOs)';
    if (c.eth.mode !== 'off') return 'The display needs the SPI bus and header pins the Ethernet hat uses: set Ethernet to off to use the display';
    if (c.lora.enabled) return 'The display needs the SPI bus and header pins the LoRa module uses: turn LoRa off to use the display';
    var pins = displayPins(d), pn = ['SCK', 'MOSI', 'CS', 'DC', 'RST', 'EN', 'BL'];
    for (var i = 0; i < 7; i++) {
      var p = pins[i];
      if (p < 0) {
        if (i < 4 || i === 6) return 'Display ' + pn[i] + ' pin is required (only RST and EN may be -1)';
        continue;
      }
      if (p > 48 || (p >= 22 && p <= 25) || RESERVED_PINS.indexOf(p) >= 0)
        return 'Display ' + pn[i] + ' pin ' + p + ' is reserved (HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37) or invalid';
      for (var j = 0; j < i; j++) if (pins[j] === p) return 'Display ' + pn[i] + ' and ' + pn[j] + ' use the same GPIO';
      var g = c.gps;
      if (g.enabled && (p === g.pins.rx || p === g.pins.tx || p === g.pins.en)) return 'Display ' + pn[i] + ' pin ' + p + ' is used by GPS';
      if (c.battery.pin >= 0 && (p === c.battery.pin || p === c.battery.ctrl_pin)) return 'Display ' + pn[i] + ' pin ' + p + ' is used by the battery monitor';
    }
    return '';
  }

  function loraDefaults(board) {
    var x = board === 'xiao';
    return { enabled: false, mode: 'ping', freq_khz: 0, tx_dbm: 14, sf: 9, bw_khz: 125, cr: 5, sync_word: 0x12, spi_mhz: 8, irq_dio: 11,
             pins: x ? { nss: 41, rst: 42, busy: 40, irq: 39, sck: 7, mosi: 9, miso: 8, rxen: 38 }
                     : { nss: 5, rst: 6, busy: 16, irq: 17, sck: 41, mosi: 40, miso: 38, rxen: -1 },
             link: { modem: 'auto', flrc_kbps: 260, key: '', beacon_s: 10, remote_cmds: true },
             meshcore: { freq_khz: 0, bw_khz: 0, sf: 0, cr: 0, bridge: true, advert_h: 12, name: '' } };
  }

  // ---- small C-string helpers ----

  function cstr(s) { var i = s.indexOf('\0'); return i < 0 ? s : s.slice(0, i); }
  function charBytes(s, i) {   // UTF-8 length of the character at i, and how many UTF-16 units it uses
    var c = s.charCodeAt(i);
    if (c < 0x80) return [1, 1];
    if (c < 0x800) return [2, 1];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.length && (s.charCodeAt(i + 1) & 0xFC00) === 0xDC00) return [4, 2];
    return [3, 1];
  }
  function u8len(s) { var n = 0; for (var i = 0; i < s.length;) { var w = charBytes(s, i); n += w[0]; i += w[1]; } return n; }
  // scpy(dst, n, src) is strncpy(dst, src, n-1): it keeps exactly n-1 bytes and may cut a multi-byte
  // character in half. The device then serves those bytes as they are and the browser decodes the
  // partial character as one U+FFFD, so that is what is stored here. The byte length the firmware's
  // checks see is slen() below.
  function scpy(s, size) {
    s = cstr(s);
    var max = size - 1;
    if (u8len(s) <= max) return s;
    var out = '', n = 0;
    for (var i = 0; i < s.length;) {
      var w = charBytes(s, i);
      if (n + w[0] > max) break;
      out += s.substr(i, w[1]); n += w[0]; i += w[1];
    }
    return n < max ? out + '�' : out;
  }
  // strlen() of the field after scpy(dst, size, s)
  function slen(s, size) { return Math.min(u8len(cstr(s)), size - 1); }
  function asciiLower(s) { return s.replace(/[A-Z]/g, function (c) { return c.toLowerCase(); }); }
  function asciiUpper(s) { return s.replace(/[a-z]/g, function (c) { return c.toUpperCase(); }); }
  function strcasecmpEq(a, b) { return asciiLower(a) === asciiLower(b); }

  // ---- IPv4 (Arduino IPAddress::fromString4 / toString) ----

  function ipParse(s) {   // -> [a,b,c,d] or null
    var acc = -1, dots = 0, b = [0, 0, 0, 0];
    for (var i = 0; i < s.length; i++) {
      var c = s.charAt(i);
      if (c >= '0' && c <= '9') {
        acc = acc < 0 ? c.charCodeAt(0) - 48 : acc * 10 + (c.charCodeAt(0) - 48);
        if (acc > 255) return null;
      } else if (c === '.') {
        if (dots === 3 || acc < 0) return null;
        b[dots++] = acc; acc = -1;
      } else return null;
    }
    if (dots !== 3 || acc < 0) return null;
    b[3] = acc;
    return b;
  }
  function ipU32(s) {
    var b = ipParse(String(s || '')) || [0, 0, 0, 0];
    return ((b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]) >>> 0;
  }
  function u32Ip(v) { return [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255].join('.'); }
  function ipNorm(s) { return u32Ip(ipU32(s)); }

  // ---- cJSON work-alike parser ----
  // Nodes: {t:'o', k:[keys], v:[values]} | {t:'a', v:[...]} | {t:'s', v} | {t:'n', v} | {t:'b', v} | {t:'z'} (null)
  // Like cJSON_Parse: leading BOM/whitespace skipped, text after the first value ignored, numbers
  // read by strtod over [0-9+-eE.], \u0000 / bad \u hex end a string (C strings), nesting limit 1000.

  function cjsonParse(text) {
    var s = cstr(String(text)), pos = 0, depth = 0;
    if (s.charCodeAt(0) === 0xFEFF) pos = 1;
    function ws() { while (pos < s.length && s.charCodeAt(pos) <= 32) pos++; }
    function fail() { throw 0; }
    function hex4(at) {
      var h = 0;
      for (var i = 0; i < 4; i++) {
        var c = s.charAt(at + i), d;
        if (c >= '0' && c <= '9') d = c.charCodeAt(0) - 48;
        else if (c >= 'a' && c <= 'f') d = c.charCodeAt(0) - 87;
        else if (c >= 'A' && c <= 'F') d = c.charCodeAt(0) - 55;
        else return 0;
        h = h * 16 + d;
      }
      return h;
    }
    function str() {
      if (s.charAt(pos) !== '"') fail();
      var end = pos + 1;
      while (end < s.length && s.charAt(end) !== '"') { if (s.charAt(end) === '\\') { if (end + 1 >= s.length) fail(); end++; } end++; }
      if (end >= s.length) fail();
      var out = '', i = pos + 1;
      while (i < end) {
        var c = s.charAt(i);
        if (c !== '\\') { out += c; i++; continue; }
        if (end - i < 2) fail();
        var e = s.charAt(i + 1);
        switch (e) {
          case 'b': out += '\b'; i += 2; break;
          case 'f': out += '\f'; i += 2; break;
          case 'n': out += '\n'; i += 2; break;
          case 'r': out += '\r'; i += 2; break;
          case 't': out += '\t'; i += 2; break;
          case '"': case '\\': case '/': out += e; i += 2; break;
          case 'u': {
            if (end - i < 6) fail();
            var cp = hex4(i + 2), len = 6;
            if (cp >= 0xDC00 && cp <= 0xDFFF) fail();
            if (cp >= 0xD800 && cp <= 0xDBFF) {
              if (end - i < 12 || s.charAt(i + 6) !== '\\' || s.charAt(i + 7) !== 'u') fail();
              var lo = hex4(i + 8);
              if (lo < 0xDC00 || lo > 0xDFFF) fail();
              out += String.fromCharCode(cp, lo); len = 12;
            } else out += String.fromCharCode(cp);
            i += len;
            break;
          }
          default: fail();
        }
      }
      pos = end + 1;
      return out;
    }
    function num() {
      var m = /^[0-9+\-eE.]{1,63}/.exec(s.slice(pos, pos + 63));
      var t = m ? /^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?/.exec(m[0]) : null;
      if (!t) fail();
      pos += t[0].length;
      return { t: 'n', v: Number(t[0]) + 0 };
    }
    function value() {
      if (s.substr(pos, 4) === 'null') { pos += 4; return { t: 'z' }; }
      if (s.substr(pos, 5) === 'false') { pos += 5; return { t: 'b', v: false }; }
      if (s.substr(pos, 4) === 'true') { pos += 4; return { t: 'b', v: true }; }
      var c = s.charAt(pos);
      if (c === '"') return { t: 's', v: str() };
      if (c === '-' || (c >= '0' && c <= '9')) return num();
      if (c === '[') return arr();
      if (c === '{') return obj();
      fail();
    }
    function arr() {
      if (++depth > 1000) fail();
      pos++; ws();
      var a = { t: 'a', v: [] };
      if (s.charAt(pos) === ']') { pos++; depth--; return a; }
      if (pos >= s.length) fail();
      pos--;
      do { pos++; ws(); a.v.push(value()); ws(); } while (s.charAt(pos) === ',');
      if (s.charAt(pos) !== ']') fail();
      pos++; depth--;
      return a;
    }
    function obj() {
      if (++depth > 1000) fail();
      pos++; ws();
      var o = { t: 'o', k: [], v: [] };
      if (s.charAt(pos) === '}') { pos++; depth--; return o; }
      if (pos >= s.length) fail();
      pos--;
      do {
        pos++; ws();
        var k = str();
        ws();
        if (s.charAt(pos) !== ':') fail();
        pos++; ws();
        o.k.push(cstr(k)); o.v.push(value());
        ws();
      } while (s.charAt(pos) === ',');
      if (s.charAt(pos) !== '}') fail();
      pos++; depth--;
      return o;
    }
    try { ws(); return value(); } catch (e) { if (e === 0) return null; throw e; }
  }

  // cJSON_GetObjectItem (case-insensitive) / ...CaseSensitive: first match, objects only
  function item(o, k, caseSensitive) {
    if (!o || o.t !== 'o') return null;
    for (var i = 0; i < o.k.length; i++)
      if (caseSensitive ? o.k[i] === k : strcasecmpEq(o.k[i], k)) return o.v[i];
    return null;
  }
  function itemIndex(o, k, caseSensitive) {
    if (!o || o.t !== 'o') return -1;
    for (var i = 0; i < o.k.length; i++)
      if (caseSensitive ? o.k[i] === k : strcasecmpEq(o.k[i], k)) return i;
    return -1;
  }
  function delItem(o, k, caseSensitive) {
    var i = itemIndex(o, k, caseSensitive);
    if (i >= 0) { o.k.splice(i, 1); o.v.splice(i, 1); }
  }
  function addItem(o, k, v) { if (o && o.t === 'o') { o.k.push(k); o.v.push(v); } return v; }
  function replaceItem(o, k, v, caseSensitive) { var i = itemIndex(o, k, caseSensitive); if (i >= 0) o.v[i] = v; }
  function isObj(n) { return !!n && n.t === 'o'; }
  function dup(n) { return JSON.parse(JSON.stringify(n)); }
  function jstr(o, k) { var v = item(o, k, true); return v && v.t === 's' ? cstr(v.v) : null; }

  // ---- uplinks (configIsUplink / configUplinks / configWanIf / configInetProbeOn / configMeshGwNumbered) ----

  var UL_ORDER = ['eth', 'halow', 'wifi', 'usb'];   // the default wan.order
  var UL_LABEL = { eth: 'Ethernet', wifi: 'Wi-Fi client', halow: 'HaLow client', usb: 'USB host (phone)' };   // wanIfLabel
  var UL_KEYS = ['dhcp', 'ip', 'mask', 'gw', 'dns1', 'dns2'];   // one uplink's addressing (UlAddr)
  function wanIfFrom(s) { var l = asciiLower(s); return Object.prototype.hasOwnProperty.call(UL_LABEL, l) ? l : null; }
  function isUplink(c, w) {
    if (w === 'eth') return !!c.eth && c.eth.mode === 'wan';
    if (w === 'wifi') return !!c.wifi && (c.wifi.mode === 'sta' || c.wifi.mode === 'apsta');
    if (w === 'halow') return !!c.halow && (c.halow.mode === 'sta' || c.halow.mode === 'mesh_point');
    if (w === 'usb') return !!c.usb && c.usb.mode === 'wan';
    return false;
  }
  function uplinksOf(c) {
    if (!c) return [];
    var order = c.wan && Array.isArray(c.wan.order) ? c.wan.order : UL_ORDER;
    return order.filter(function (w) { return isUplink(c, w); });
  }
  function primaryOf(c) { return uplinksOf(c)[0] || 'none'; }
  // A mesh gateway with a number (halow.mesh_gw_id 1-4; none on the Morse backend, where the
  // mesh modes are rejected anyway): one of several gateways on one mesh
  function meshGwNumbered(c) { return !!c.halow && c.halow.mode === 'mesh_gw' && c.halow.mesh_gw_id >= 1; }
  // configMeshPointFollows: a mesh point that follows the numbered gateways (mesh_select not off)
  function meshPointFollows(c) { return !!c.halow && c.halow.mode === 'mesh_point' && c.halow.mesh_select !== 'off'; }
  function meshUses5357(c) { return meshGwNumbered(c) || meshPointFollows(c); }   // configMeshUses5357
  var MESHGW_PORT = 5357;
  function meshSlice(k) { var lo = 100 + 25 * (k - 1); return [lo, lo + 24]; }   // configMeshSlice
  function hasEnabledUdpForward(c, port) {
    return (c.port_forwards || []).some(function (p) { return p.enabled && p.proto === 'udp' && p.ext_port === port; });
  }
  function inetProbeOn(c) {
    var p = c.wan.inet_probe;
    return p === 'on' ? true : p === 'off' ? false : uplinksOf(c).length >= 2 || meshGwNumbered(c);
  }
  function addrOf(w) { var a = {}; UL_KEYS.forEach(function (k) { a[k] = w[k]; }); return a; }
  function sameField(k, a, b) { return k === 'dhcp' ? a === b : ipNorm(a) === ipNorm(b); }   // one UL_KEYS field
  function sameAddr(a, b) { return UL_KEYS.every(function (k) { return sameField(k, a[k], b[k]); }); }

  // ---- several BASEs (configHalowBases / configHalowDefaultCreds / configBaseWdMinMinutes) ----

  // A BSSID as the firmware keeps it (6 bytes) and prints it: upper case, '' when empty or all zero
  function bssidStr(s) {
    s = typeof s === 'string' ? cstr(s) : '';
    return /^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$/.test(s) && /[1-9A-Fa-f]/.test(s) ? asciiUpper(s) : '';
  }
  function halowBases(c) {
    var n = 0, b = c.halow.bases || [];
    for (var i = 0; i < HLR_BASES; i++) if (bssidStr(b[i])) n++;
    return n;
  }
  // Any AP with these could capture a remote that does not keep to its listed BASEs.
  function halowDefaultCreds(c) { return c.halow.ssid === HALOW_DEFAULT_SSID || c.halow.pass === HALOW_DEFAULT_PASS; }
  // A move takes at most fail_s, the pin wait (50 s) and 60 s of association slack. The WAN
  // watchdog (WAN down for N minutes) must not restart a remote in the middle of one.
  function baseWdMinMinutes(c) { var m = Math.floor((c.halow.fail_s + 110 + 59) / 60); return m < 5 ? 5 : m; }

  // ---- defaults (configDefaults) ----

  function lanDefaults(third) {
    return { ip: '192.168.' + third + '.1', mask: '255.255.255.0', dhcp: true, dhcp_start: '192.168.' + third + '.100',
             dhcp_end: '192.168.' + third + '.199', lease_min: 120, nat: true, isolate: false };
  }

  // The USB LAN's default third octet for a factory MAC (configUsbThirdForMac): 170 + FNV-1a 32 of
  // the 6 MAC bytes % 80, so 170..249, with 178 (the Fritz!Box LAN) moved to 179.
  // tools/check_validate_parity.js checks it against the expectations written in config.cpp.
  function usbDefaultThird(mac) {
    var b = String(mac).split(':'), h = 0x811c9dc5;
    for (var i = 0; i < 6; i++) {
      h ^= parseInt(b[i], 16) & 0xff;
      h = Math.imul(h, 0x01000193) >>> 0;
    }
    var n = 170 + (h >>> 0) % 80;
    return n === 178 ? 179 : n;
  }

  // WAN: the legacy mirror of the primary uplink, and the template of every uplink
  function wanTemplate() { return { dhcp: true, ip: '192.168.1.2', mask: '255.255.255.0', gw: '192.168.1.1', dns1: '1.1.1.1', dns2: '8.8.8.8' }; }
  function wanDefaults() {
    var t = wanTemplate, w = t();
    w.order = UL_ORDER.slice();
    w.ifs = { eth: t(), wifi: t(), halow: t(), usb: t() };
    w.inet_probe = 'auto'; w.probe = ['1.1.1.1', '8.8.8.8']; w.probe_s = 5; w.fail_n = 3; w.ok_n = 3;
    w.failback_s = 60; w.wifi_standby = 'hot';
    return w;
  }

  function defaults(board, backend) {
    board = boardOf(board);
    var suffix = MAC_SUFFIX[board];
    var c = {
      sys: { hostname: ('rc32-' + suffix).toLowerCase(), admin_user: 'admin', admin_pass: 'admin',
             ntp: 'pool.ntp.org', tz: 'UTC0', remote_admin: false, dns_proxy: true, dns1: '0.0.0.0', dns2: '0.0.0.0',
             wan_watchdog_min: 0, mdns: true, share_clients: true, auto_update: false, update_hour: 4, mgmt_parent_pair: true,
             remote_admin_from: [] },
      wan: wanDefaults(),
      eth: { mode: 'wan', chip: 'auto', lan: lanDefaults(110),
             pins: { cs: 42, sck: 41, mosi: 40, miso: 38, rst: 39, 'int': 4 }, spi_mhz: 20, speed: 0 },
      wifi: { mode: 'ap', ap_ssid: 'HaLowRouter-' + suffix, ap_pass: 'halowsetup', ap_channel: 6, ap_hidden: false,
              ap_max_clients: 8, lan: lanDefaults(4), sta_ssid: '', sta_pass: '', tx_power_qdbm: 0, blocked: [] },
      halow: { mode: 'ap', region: 'US', ssid: HALOW_DEFAULT_SSID, pass: HALOW_DEFAULT_PASS, channel: 28, bw: 8, max_stas: 8,
               tx_power_dbm: 0, beacon_tu: 0, dtim: 0, ap_isolate: false, lan: lanDefaults(150), mesh_peers: ['', '', '', ''],
               // no BASEs listed: the BASE selector stays off (the same on every board and backend)
               bases: ['', '', '', ''], base_names: ['', '', '', ''], bases_only: false, failback: false, fail_s: 40,
               // several gateways on one mesh: the only gateway; a mesh point follows them when several announce
               mesh_gw_id: 0, mesh_prio: 5, mesh_select: 'auto', mesh_failback_s: 60 },
      // wan_admin: the USB host itself (the phone) may use the web UI over the USB uplink (wan mode only)
      usb: { mode: 'off', offer_gateway: true, wan_admin: true, lan: lanDefaults(usbDefaultThird(SAMPLE_MAC[board])) },
      lora: loraDefaults(board),
      gps: gpsDefaults(board),
      battery: batteryDefaults(board),
      display: displayDefaults(),
      port_forwards: []
    };
    if (backendOf(board, backend) === 'morse') {
      // The Morse backend has no HaLow AP: a HaLow client (the "remote" role), Ethernet as a LAN.
      c.halow.mode = 'sta';
      c.eth.mode = 'lan';
    }
    if (board === 'xiao') {
      // XIAO: HaLow uplink -> USB network LAN, no Ethernet, 2.4 GHz radio off (release build:
      // not HLR_XIAO_STAGING).
      c.sys.hostname = ('xiao-' + suffix).toLowerCase();
      c.eth.mode = 'off';
      c.eth.pins = { cs: -1, sck: -1, mosi: -1, miso: -1, rst: -1, 'int': -1 };
      c.wifi.mode = 'off';
      c.halow.mode = 'sta';
      c.usb.mode = 'lan';
      c.usb.offer_gateway = true;
    }
    return c;
  }

  // mock_server.py sample world: a BASE unit (Ethernet WAN, Wi-Fi AP, HaLow AP) with three port
  // forwards; with --board xiao, xiao_config() (which equals the XIAO factory defaults).
  // world "phone" (rc32 only), as mock_server.py --usb-wan: SegAP's "Phone is the router". The
  // phone on the USB port is the only uplink (usb.mode "wan", Ethernet off), with the static
  // address SegAP writes for its first link (10.48.1.2/24, the phone 10.48.1.1).
  function sampleConfig(board, world) {
    board = boardOf(board);
    var c = defaults(board);
    if (board === 'rc32') {
      c.port_forwards = [
        { enabled: true, name: 'remote-web', proto: 'tcp', ext_port: 8081, ip: '192.168.150.100', port: 80 },
        { enabled: true, name: 'camera', proto: 'tcp', ext_port: 8554, ip: '192.168.150.100', port: 554 },
        { enabled: false, name: 'sensor-udp', proto: 'udp', ext_port: 5683, ip: '192.168.4.120', port: 5683 }
      ];
      if (world === 'phone') {
        c.eth.mode = 'off';
        c.usb.mode = 'wan';
        c.usb.wan_admin = true;
        c.wan.ifs.usb = { dhcp: false, ip: '10.48.1.2', mask: '255.255.255.0', gw: '10.48.1.1', dns1: '1.1.1.1', dns2: '8.8.8.8' };
        ['dhcp', 'ip', 'mask', 'gw', 'dns1', 'dns2'].forEach(function (k) { c.wan[k] = c.wan.ifs.usb[k]; });   // the one uplink
        c.sys.dns_proxy = true;
      }
    } else {
      c.sys.hostname = 'halow-xiao-5e10';
      c.eth.mode = 'off';
      c.wifi.mode = 'off';
      c.halow.mode = 'sta'; c.halow.region = 'US';
      c.usb.mode = 'lan';
      c.port_forwards = [];
    }
    return c;
  }

  // Fill anything missing in a stored config from the defaults (the demo keeps cfg in browser storage).
  function fill(c, d) {
    if (!c || typeof c !== 'object') return dup(d);
    for (var k in d) {
      if (!Object.prototype.hasOwnProperty.call(d, k)) continue;
      if (!(k in c) || c[k] === null || typeof c[k] !== typeof d[k]) c[k] = dup(d[k]);
      else if (d[k] && typeof d[k] === 'object' && !Array.isArray(d[k])) fill(c[k], d[k]);
    }
    return c;
  }
  // A config from before 1.3.0 (demo storage) has only the legacy wan block. Like configParse on
  // such a saved config, it addresses the primary uplink, or every uplink while there is none.
  function migrateWan(c, d) {
    if (!c || !c.wan || typeof c.wan !== 'object' || (c.wan.ifs && typeof c.wan.ifs === 'object')) return c;
    var legacy = {}, p = primaryOf(c);
    UL_KEYS.forEach(function (k) { legacy[k] = k in c.wan ? c.wan[k] : d.wan[k]; });
    c.wan.ifs = dup(d.wan.ifs);
    (p === 'none' ? UL_ORDER : [p]).forEach(function (w) { c.wan.ifs[w] = dup(legacy); });
    return c;
  }
  // fill() leaves arrays alone: a stored wan.order from before the USB uplink lacks "usb", which the
  // firmware's parse appends (the names left out, in the default order)
  function fillOrder(c) {
    if (c && c.wan && Array.isArray(c.wan.order))
      UL_ORDER.forEach(function (w) { if (c.wan.order.indexOf(w) < 0) c.wan.order.push(w); });
    return c;
  }
  function canon(cfg, board) { var d = defaults(board); return fillOrder(fill(migrateWan(cfg ? dup(cfg) : null, d), d)); }
  // A running config as configToJson gives it may leave the unused USB uplink out (wanToJson): the
  // firmware's RouterConfig always has all four, with the template block
  function fullUplinks(c) {
    if (c && c.wan && c.wan.ifs && !c.wan.ifs.usb) c.wan.ifs.usb = wanTemplate();
    return fillOrder(c);
  }

  // ---- serialization (configToJson) ----

  function addrToJson(a) {
    return { dhcp: !!a.dhcp, ip: ipNorm(a.ip), mask: ipNorm(a.mask), gw: ipNorm(a.gw), dns1: ipNorm(a.dns1), dns2: ipNorm(a.dns2) };
  }
  // the legacy keys keep addressing the primary uplink, for older tools and firmware
  function wanToJson(c) {
    var w = c.wan, p = primaryOf(c), o = addrToJson(p !== 'none' ? w.ifs[p] : w);
    // Downgrade safety: firmware up to 1.5 rejects "usb" in wan.order / wan.ifs and its boot repair would
    // then drop the whole wan section. A unit that does not use the USB uplink (usb.mode not "wan", usb
    // last in the order, its block the untouched template) leaves it out; the parse appends it again.
    var hideUsb = c.usb.mode !== 'wan' && w.order[w.order.length - 1] === 'usb' && sameAddr(w.ifs.usb, wanTemplate());
    o.order = w.order.filter(function (x) { return !(hideUsb && x === 'usb'); });
    o.ifs = { eth: addrToJson(w.ifs.eth), wifi: addrToJson(w.ifs.wifi), halow: addrToJson(w.ifs.halow) };
    if (!hideUsb) o.ifs.usb = addrToJson(w.ifs.usb);
    o.inet_probe = w.inet_probe;
    o.probe = [ipNorm(w.probe[0]), ipNorm(w.probe[1])];
    o.probe_s = w.probe_s; o.fail_n = w.fail_n; o.ok_n = w.ok_n; o.failback_s = w.failback_s;
    o.wifi_standby = w.wifi_standby;
    return o;
  }

  function lanToJson(l) {
    return { ip: ipNorm(l.ip), mask: ipNorm(l.mask), dhcp: !!l.dhcp, dhcp_start: ipNorm(l.dhcp_start),
             dhcp_end: ipNorm(l.dhcp_end), lease_min: l.lease_min, nat: !!l.nat, isolate: !!l.isolate };
  }

  function toJson(cin, includeSecrets) {
    var c = canon(cin, looksXiao(cin) ? 'xiao' : 'rc32');
    // masked unless includeSecrets: "" plus <key>_set; the open-network flags in both forms (configToJson)
    function secrets(o, list) {
      list.forEach(function (kv) {
        var k = kv[0], v = o[k] || '';
        if (!includeSecrets) { o[k] = ''; o[k + '_set'] = v !== ''; }
        if (kv[1]) o[kv[1]] = v === '';
      });
      return o;
    }
    var s = c.sys, e = c.eth, f = c.wifi, h = c.halow, u = c.usb, lo = c.lora;
    var peers = [], bases = [], names = [];
    for (var i = 0; i < 4; i++) peers.push(h.mesh_peers && typeof h.mesh_peers[i] === 'string' ? h.mesh_peers[i] : '');
    for (i = 0; i < HLR_BASES; i++) {
      bases.push(bssidStr(h.bases && h.bases[i]));
      names.push(h.base_names && typeof h.base_names[i] === 'string' ? h.base_names[i] : '');
    }
    return {
      sys: { hostname: s.hostname, admin_user: s.admin_user, admin_pass: includeSecrets ? s.admin_pass : '', ntp: s.ntp,
             tz: s.tz, remote_admin: !!s.remote_admin, dns_proxy: !!s.dns_proxy, dns1: ipNorm(s.dns1), dns2: ipNorm(s.dns2),
             wan_watchdog_min: s.wan_watchdog_min, mdns: !!s.mdns, share_clients: !!s.share_clients,
             auto_update: !!s.auto_update, update_hour: s.update_hour, mgmt_parent_pair: s.mgmt_parent_pair !== false,
             remote_admin_from: (s.remote_admin_from || []).slice() },
      wan: wanToJson(c),
      eth: { mode: e.mode, chip: e.chip, lan: lanToJson(e.lan),
             pins: { cs: e.pins.cs, sck: e.pins.sck, mosi: e.pins.mosi, miso: e.pins.miso, rst: e.pins.rst, 'int': e.pins['int'] },
             spi_mhz: e.spi_mhz, speed: e.speed === 10 ? '10' : e.speed === 100 ? '100' : 'auto' },
      wifi: secrets({ mode: f.mode, ap_ssid: f.ap_ssid, ap_pass: f.ap_pass, ap_channel: f.ap_channel, ap_hidden: !!f.ap_hidden,
              ap_max_clients: f.ap_max_clients, lan: lanToJson(f.lan), sta_ssid: f.sta_ssid, sta_pass: f.sta_pass,
              tx_power_qdbm: f.tx_power_qdbm, blocked: (f.blocked || []).slice() }, [['ap_pass', 'ap_open'], ['sta_pass', 'sta_open']]),
      halow: secrets({ mode: h.mode, region: h.region, ssid: h.ssid, pass: h.pass, channel: h.channel, bw: h.bw,
               max_stas: h.max_stas, tx_power_dbm: h.tx_power_dbm, beacon_tu: h.beacon_tu, dtim: h.dtim,
               ap_isolate: !!h.ap_isolate, lan: lanToJson(h.lan), mesh_peers: peers, bases: bases, base_names: names, bases_only: !!h.bases_only,
               failback: !!h.failback, fail_s: h.fail_s, mesh_gw_id: h.mesh_gw_id, mesh_prio: h.mesh_prio,
               mesh_select: String(h.mesh_select), mesh_failback_s: h.mesh_failback_s }, [['pass', 'open']]),
      usb: { mode: u.mode, offer_gateway: !!u.offer_gateway, lan: lanToJson(u.lan), wan_admin: !!u.wan_admin },
      lora: { enabled: !!lo.enabled, mode: lo.mode, freq_khz: lo.freq_khz, tx_dbm: lo.tx_dbm, sf: lo.sf, bw_khz: lo.bw_khz, cr: lo.cr,
              sync_word: lo.sync_word, spi_mhz: lo.spi_mhz, irq_dio: lo.irq_dio,
              pins: { nss: lo.pins.nss, rst: lo.pins.rst, busy: lo.pins.busy, irq: lo.pins.irq, sck: lo.pins.sck, mosi: lo.pins.mosi,
                      miso: lo.pins.miso, rxen: lo.pins.rxen },
              link: secrets({ modem: lo.link.modem, flrc_kbps: lo.link.flrc_kbps, key: lo.link.key, beacon_s: lo.link.beacon_s,
                      remote_cmds: !!lo.link.remote_cmds }, [['key', null]]),
              meshcore: { freq_khz: lo.meshcore.freq_khz, bw_khz: lo.meshcore.bw_khz, sf: lo.meshcore.sf, cr: lo.meshcore.cr,
                          bridge: !!lo.meshcore.bridge, advert_h: lo.meshcore.advert_h, name: lo.meshcore.name } },
      gps: { enabled: !!c.gps.enabled, pins: { rx: c.gps.pins.rx, tx: c.gps.pins.tx, en: c.gps.pins.en }, en_high: !!c.gps.en_high,
             baud: c.gps.baud, set_clock: !!c.gps.set_clock },
      battery: { pin: c.battery.pin, divider: Math.round(c.battery.divider * 100) / 100, ctrl_pin: c.battery.ctrl_pin,
                 ctrl_high: !!c.battery.ctrl_high },
      display: (function (d) {
        return { enabled: !!d.enabled, flip: !!d.flip, brightness: d.brightness, sleep_s: d.sleep_s, page_s: d.page_s, refresh_s: d.refresh_s,
                 spi_mhz: d.spi_mhz, pins: { sck: d.pins.sck, mosi: d.pins.mosi, cs: d.pins.cs, dc: d.pins.dc, rst: d.pins.rst, en: d.pins.en, bl: d.pins.bl },
                 pages: d.pages.map(function (pg) { return { title: pg.title, size: pg.size, labels: !!pg.labels, items: pg.items.slice() }; }) };
      })(c.display || displayDefaults()),
      port_forwards: (c.port_forwards || []).map(function (p) {
        return { enabled: !!p.enabled, name: p.name, proto: p.proto === 'udp' ? 'udp' : 'tcp', ext_port: p.ext_port,
                 ip: ipNorm(p.ip), port: p.port };
      })
    };
  }

  function looksXiao(c) {
    if (!c || !c.eth || !c.wifi) return false;
    var p = c.eth.pins || {};
    return c.eth.mode === 'off' && c.wifi.mode === 'off' &&
      [p.cs, p.sck, p.mosi, p.miso, p.rst, p['int']].every(function (x) { return x === -1; });
  }

  // ---- regulatory lookup (mmwlan_lookup_regulatory_domain + the channel table) ----

  // Channel list of a region, or null when the region is not in the database. Always the table
  // above: it is the list the firmware links (AU = s1g_channel_list_au_80211_2020; the 802.11-2024
  // AU list is discarded at link time), so it must not be replaced by other demo data.
  function regionChannels(region) {
    if (region.length !== 2 || !Object.prototype.hasOwnProperty.call(REGDB, region)) return null;
    var out = [], t = REGDB[region];
    for (var bw in t) t[bw].forEach(function (ch) { out.push({ ch: ch, bw: Number(bw) }); });
    return out;
  }

  // ---- validate() ----

  function validMask(v) {
    if (v === 0) return false;
    var inv = (~v) >>> 0;
    return ((inv & ((inv + 1) >>> 0)) >>> 0) === 0;
  }
  function overlaps(aIp, aMask, bIp, bMask) { var m = (aMask & bMask) >>> 0; return ((aIp & m) >>> 0) === ((bIp & m) >>> 0); }
  function isMac(s) { return /^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$/.test(s) && !(parseInt(s.slice(0, 2), 16) & 1); }

  function validateLan(name, l) {
    var mask = ipU32(l.mask);
    if (!validMask(mask)) return name + ': invalid netmask';
    var ip = ipU32(l.ip), m = mask, nm = (~m) >>> 0, net = (ip & m) >>> 0;
    if (((ip & nm) >>> 0) === 0 || ((ip | m) >>> 0) === 0xFFFFFFFF) return name + ': router IP is network/broadcast address';
    if (l.dhcp) {
      var s = ipU32(l.dhcp_start), e = ipU32(l.dhcp_end);
      if (((s & m) >>> 0) !== net || ((e & m) >>> 0) !== net) return name + ': DHCP range not inside the subnet';
      if (s >= e) return name + ': DHCP start must be below the end address';
      if (ip >= s && ip <= e) return name + ': DHCP range includes the router IP';
      if (((s & nm) >>> 0) === 0 || ((e | m) >>> 0) === 0xFFFFFFFF) return name + ': DHCP range includes the network/broadcast address';
      // ESP-IDF's DHCP server serves at most 100 addresses, all in the router address's /24
      if (e - s + 1 > 100) return name + ': DHCP pool can hold at most 100 addresses';
      if ((s >>> 8) !== (ip >>> 8) || (e >>> 8) !== (ip >>> 8)) return name + ': DHCP pool must be in the same /24 as the router IP';
    }
    return '';
  }

  // GPIOs the W5500/W5100 must not use on the HT-RC3268; ESP32-S3 has no GPIO 22-25.
  var RESERVED_PINS = [0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 19, 20, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37];
  function badEthPin(p, optional) {
    if (optional && p === -1) return false;
    if (p < 0 || p > 48 || (p >= 22 && p <= 25)) return true;
    return RESERVED_PINS.indexOf(p) >= 0;
  }

  // meshGwLanOk: a numbered mesh gateway's HaLow LAN rules; the reason, or ''
  function meshGwLanErr(c) {
    var k = c.halow.mesh_gw_id, sl = meshSlice(k), l = c.halow.lan, pre = 'Mesh gateway ' + k + ': ';
    var ip = ipU32(l.ip), s = ipU32(l.dhcp_start), e = ipU32(l.dhcp_end);
    if (ipU32(l.mask) !== 0xFFFFFF00) return pre + 'the HaLow LAN must be a /24 (netmask 255.255.255.0)';
    if ((ip & 0xFF) !== k) return pre + 'the router IP must end in .' + k;
    if (!l.dhcp) return pre + 'the HaLow DHCP server must be on';
    if ((s & 0xFF) < sl[0] || (e & 0xFF) > sl[1])
      return pre + 'the DHCP pool must lie inside .' + sl[0] + '-.' + sl[1] + ", this gateway's share of the mesh subnet";
    if (!l.nat) return pre + 'NAT must be on (mesh points reach the internet through this gateway)';
    return '';
  }

  // blen: byte lengths of strings set by this request (slen), which can differ from u8len() of the
  // stored value when scpy() cut a character in half; values not in blen came from the base config.
  function validate(c, board, blen, backend) {
    var s = c.sys, f = c.wifi, h = c.halow, e = c.eth, u = c.usb, w = c.wan, i, j, k, v;
    backend = backendOf(board, backend);
    blen = blen || {};
    function blenOf(k, v) { return blen[k] != null ? blen[k] : u8len(v); }
    if (!halowModeAllowed(backend, h.mode)) return "This firmware's HaLow backend (Morse) supports only Disabled or Client / station";
    if (!usbModeAllowed(backend, u.mode)) return 'USB uplink needs the Heltec HaLow backend';
    if (h.mode !== 'off' && !regionAllowed(board, h.region))
      return 'HaLow region must be US, CA or AU on the XIAO (its module is certified for 902-928 MHz only)';
    if (!boardHasWifi(board) && f.mode !== 'off') return 'The XIAO build keeps the 2.4 GHz Wi-Fi radio off';
    if (!boardHasEth(board) && e.mode !== 'off') return 'Ethernet is not available on the XIAO build';
    var ul = uplinksOf(c), wans = ul.length, max = maxUplinks(backend);
    if (wans > max)
      return max === 1 ? 'Only one interface can be the WAN (uplink): Ethernet WAN, Wi-Fi client, or HaLow client/mesh point'
                       : 'At most ' + max + ' uplinks';
    if (wans > 1 && !s.dns_proxy)
      return 'Several uplinks need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the upstream DNS changes with the active uplink';
    // "WAN: ..." as before with one uplink; with several, each message names its uplink
    function wanPrefix(x) { return wans === 1 ? 'WAN: ' : 'WAN (' + UL_LABEL[x] + '): '; }
    if (!s.hostname) return 'hostname required';
    if (!/^[A-Za-z0-9-]*$/.test(s.hostname)) return "hostname may only contain letters, digits and '-'";
    if (!s.admin_user || blenOf('admin_pass', s.admin_pass) < 4) return 'admin user and a password of at least 4 characters are required';

    var lans = [], names = [];
    if (e.mode === 'lan') { lans.push(e.lan); names.push('Ethernet LAN'); }
    if (f.mode === 'ap' || f.mode === 'apsta') { lans.push(f.lan); names.push('Wi-Fi AP LAN'); }
    if (h.mode === 'ap' || h.mode === 'mesh_gw') { lans.push(h.lan); names.push('HaLow LAN'); }
    if (u.mode === 'lan') { lans.push(u.lan); names.push('USB LAN'); }
    var n = lans.length, err;
    for (i = 0; i < n; i++) {
      if ((err = validateLan(names[i], lans[i]))) return err;
      for (j = 0; j < i; j++)
        if (overlaps(ipU32(lans[i].ip), ipU32(lans[i].mask), ipU32(lans[j].ip), ipU32(lans[j].mask)))
          return names[i] + ' overlaps ' + names[j];
      for (k = 0; k < wans; k++) {
        var la = w.ifs[ul[k]];
        if (!la.dhcp && overlaps(ipU32(lans[i].ip), ipU32(lans[i].mask), ipU32(la.ip), ipU32(la.mask)))
          return names[i] + (wans === 1 ? ' overlaps the WAN subnet' : ' overlaps the ' + UL_LABEL[ul[k]] + ' uplink subnet');
      }
    }
    // Keep the web UI reachable: a LAN, or a WAN with remote admin on, or the USB uplink with admin from
    // the USB host (the phone) on. An isolated LAN does not count
    if (!lans.some(function (l) { return !l.isolate; }) && !(wans && s.remote_admin) && !(u.mode === 'wan' && u.wan_admin))
      return n ? 'Every LAN is isolated and remote admin is off: the web UI would be unreachable' :
             'No LAN interface (Ethernet LAN, Wi-Fi AP, HaLow AP/mesh gateway or USB LAN) and remote admin is off: the web UI would be unreachable';
    for (k = 0; k < wans; k++) {
      var a = w.ifs[ul[k]];
      if (a.dhcp) continue;
      var wip = ipU32(a.ip), wm = ipU32(a.mask), gw = ipU32(a.gw);
      if (!validMask(wm)) return wanPrefix(ul[k]) + 'invalid netmask';
      if (!wip || ((wip & ~wm) >>> 0) === 0 || ((wip | wm) >>> 0) === 0xFFFFFFFF) return wanPrefix(ul[k]) + 'a valid static IP is required';
      if (!gw || gw === wip || ((gw & wm) >>> 0) !== ((wip & wm) >>> 0)) return wanPrefix(ul[k]) + 'gateway must be another host in the WAN subnet';
      for (v = 0; v < k; v++) {   // the same subnet is fine (warned at runtime), the same address is not
        var b = w.ifs[ul[v]];
        if (!b.dhcp && ipU32(b.ip) === wip)
          return 'WAN (' + UL_LABEL[ul[v]] + ') and WAN (' + UL_LABEL[ul[k]] + ') use the same static IP ' + u32Ip(wip);
      }
    }
    if (inetProbeOn(c)) {
      var pr = [ipU32(w.probe[0]), ipU32(w.probe[1])];
      if (!pr[0] && !pr[1]) return 'Internet probe needs at least one address (or set wan.inet_probe to off)';
      for (v = 0; v < 2; v++) {
        var d0 = pr[v];
        if (!d0) continue;
        var badp = (d0 >>> 24) === 0 || (d0 >>> 24) === 127 || (d0 >>> 28) >= 0xE;   // 0/8, loopback, multicast/reserved, broadcast
        for (k = 0; k < n && !badp; k++) {
          var pm = ipU32(lans[k].mask);
          badp = ((d0 & pm) >>> 0) === ((ipU32(lans[k].ip) & pm) >>> 0);
        }
        if (badp) return 'wan.probe: ' + u32Ip(d0) + ' is not a public host outside the LANs';
      }
    }

    if (f.mode !== 'off') {
      if (f.mode === 'ap' || f.mode === 'apsta') {
        if (!f.ap_ssid) return 'Wi-Fi AP SSID required';
        var pl = blenOf('ap_pass', f.ap_pass);
        if (pl && (pl < 8 || pl > 63)) return 'Wi-Fi AP password must be 8-63 characters (or empty for open)';
        if (f.ap_channel < 1 || f.ap_channel > WIFI_MAX_CHANNEL) return 'Wi-Fi AP channel must be 1-' + WIFI_MAX_CHANNEL;
        if (f.ap_max_clients < 1 || f.ap_max_clients > 10) return 'Wi-Fi AP max clients must be 1-10';
      }
      if ((f.mode === 'sta' || f.mode === 'apsta') && !f.sta_ssid) return 'Wi-Fi client SSID required';
    }
    if (h.mode !== 'off') {
      if (!h.ssid) return 'HaLow SSID / mesh ID required';
      var hl = blenOf('halow_pass', h.pass);
      if (hl && hl < 8) return 'HaLow password must be at least 8 characters (or empty for open)';
      if (h.bw && h.bw !== 1 && h.bw !== 2 && h.bw !== 4 && h.bw !== 8) return 'HaLow bandwidth must be 1, 2, 4 or 8 MHz';
      if (h.max_stas < 1 || h.max_stas > 8) return 'HaLow max stations must be 1-8';
      // DTIM > 1 made the Morse AP lose most traffic forwarded to stations in testing
      if (h.dtim > 1) return 'HaLow DTIM period above 1 is not supported (causes heavy packet loss)';
      var cl = regionChannels(h.region);
      if (!cl) return "HaLow region '" + h.region + "' is not in the regulatory database";
      if (h.mode !== 'sta') {   // the channel is chosen by the AP side
        var found = cl.some(function (x) { return x.ch === h.channel && (!h.bw || x.bw === h.bw); });
        if (!found) return 'HaLow channel ' + h.channel + ' / ' + h.bw + ' MHz does not exist in region ' + h.region;
      }
      for (i = 0; i < 4; i++) {
        var m = h.mesh_peers[i] || '';
        if (m && !isMac(m)) return 'mesh peer ' + (i + 1) + ': MAC must look like AA:BB:CC:DD:EE:FF (unicast)';
      }
      // Several BASEs: no BSSID twice in any HaLow mode, but only a station uses the list (an AP or
      // a mesh node ignores it), so the BASE selector's own rules apply to a station only
      for (i = 0; i < HLR_BASES; i++)
        for (j = 0; j < i; j++)
          if (bssidStr(h.bases[i]) && bssidStr(h.bases[i]) === bssidStr(h.bases[j]))
            return 'HaLow BASE ' + (j + 1) + ' and BASE ' + (i + 1) + ' have the same BSSID';
      if (h.mode === 'sta') {
        var nb = halowBases(c), wdMin = baseWdMinMinutes(c);
        if (h.bases_only && !nb) return 'Listed BASEs only needs at least one BASE BSSID (halow.bases)';
        if (nb && !s.dns_proxy)
          return 'Several BASEs need the DNS proxy (sys.dns_proxy): LAN devices must ask the router, because the upstream DNS can change with the BASE';
        if (nb && s.wan_watchdog_min && s.wan_watchdog_min < wdMin)
          return 'WAN watchdog (sys.wan_watchdog_min) must be off or at least ' + wdMin +
                 ' minutes with BASEs listed: a move between BASEs can take fail_s + 110 s';
      }
    }
    // several gateways on one mesh
    if (meshGwNumbered(c)) {
      if ((err = meshGwLanErr(c))) return err;
      if (!s.dns_proxy) return 'Several mesh gateways need the DNS proxy (sys.dns_proxy): mesh points send their DNS queries to the gateway they use';
    }
    if (meshPointFollows(c) && !s.dns_proxy)
      return 'A mesh point that follows several gateways needs the DNS proxy (sys.dns_proxy), or set halow.mesh_select to off';
    if (e.mode !== 'off') {
      if (e.spi_mhz < 1 || e.spi_mhz > 40) return 'Ethernet SPI clock must be 1-40 MHz (the W5100 is capped at 13 MHz)';
      var pins = [e.pins.cs, e.pins.sck, e.pins.mosi, e.pins.miso, e.pins.rst, e.pins['int']];
      var pn = ['CS', 'SCK', 'MOSI', 'MISO', 'RST', 'INT'];
      for (i = 0; i < 6; i++) {
        if (badEthPin(pins[i], i >= 4))
          return 'Ethernet ' + pn[i] + ' pin ' + pins[i] + ' is reserved (HaLow 1,3,8-14, BOOT 0, USB 19/20, flash/PSRAM 26-37) or invalid';
        for (j = 0; j < i; j++)
          if (pins[i] >= 0 && pins[i] === pins[j]) return 'Ethernet ' + pn[i] + ' and ' + pn[j] + ' use the same GPIO';
      }
    }
    if ((v = loraValidate(c, board))) return v;
    if ((v = gpsValidate(c, board))) return v;
    if ((v = batteryValidate(c, board))) return v;
    if ((v = displayValidate(c, board))) return v;
    var pf = c.port_forwards;
    for (i = 0; i < pf.length; i++) {
      var p = pf[i], udp = p.proto === 'udp';
      if (!p.ext_port || !p.port) return 'port forward: ports must be 1-65535';
      if (!p.enabled) continue;
      if ((!udp && p.ext_port === 80) || (udp && (p.ext_port === 53 || p.ext_port === 67 || p.ext_port === 5353)) ||
          (udp && p.ext_port === 5356 && s.share_clients) || (udp && p.ext_port === MESHGW_PORT && meshUses5357(c)))
        return 'port forward: external port ' + p.ext_port + '/' + (udp ? 'udp' : 'tcp') +
               ' is used by the router itself (web UI, DNS, DHCP, mDNS, client-list sharing or mesh gateway announcements)';
      var d = ipU32(p.ip);
      var bad = !d || d === 0xFFFFFFFF || (d >>> 24) === 127 || (d >>> 28) === 0xE;
      var inLan = false;
      for (k = 0; k < n; k++) {
        var lip = ipU32(lans[k].ip), lm = ipU32(lans[k].mask), lnm = (~lm) >>> 0;
        var sameNet = ((d & lm) >>> 0) === ((lip & lm) >>> 0);
        if (d === lip || (sameNet && (((d & lnm) >>> 0) === 0 || ((d | lm) >>> 0) === 0xFFFFFFFF))) bad = true;
        if (sameNet) inLan = true;
      }
      for (k = 0; k < wans; k++)
        if (!w.ifs[ul[k]].dhcp && d === ipU32(w.ifs[ul[k]].ip)) bad = true;
      if (bad) return 'port forward: destination ' + u32Ip(d) + ' is not a valid host (it is the router itself, a network/broadcast or reserved address)';
      if (!inLan) return 'port forward: destination ' + u32Ip(d) + ' is not inside any LAN subnet';
      for (j = 0; j < i; j++)
        if (pf[j].enabled && (pf[j].proto === 'udp') === udp && pf[j].ext_port === p.ext_port)
          return 'port forward: duplicate external port ' + p.ext_port;
    }
    return '';
  }

  // ---- configParse(): a parsed JSON tree on top of base ----
  // Missing keys keep the base value (partial updates); unknown keys are ignored; every value is
  // type- and range-checked here, cross-field rules are in validate().

  var HALOW_MODES = ['off', 'ap', 'sta', 'mesh_gw', 'mesh_point'];
  var WIFI_MODES = ['off', 'ap', 'sta', 'apsta'];
  var ETH_MODES = ['off', 'wan', 'lan'];
  var USB_MODES = ['off', 'lan', 'wan'];
  var LORA_MODES = ['ping', 'link', 'meshcore'];
  var ETH_CHIPS = ['auto', 'w5500', 'w5100'];
  function modeFrom(list, s) { var l = asciiLower(s); return list.indexOf(l) >= 0 ? l : null; }
  // halow.bases / halow.base_names: an array of at most HLR_BASES strings
  function baseList(a) { return a.t === 'a' && a.v.length <= HLR_BASES && a.v.every(function (x) { return x.t === 's'; }); }
  // A BASE label (baseNameCpy): control characters dropped, then cut to 15 bytes without splitting
  // a UTF-8 character.
  function baseName(s) {
    s = cstr(s).replace(/[\x01-\x1f\x7f]/g, '');
    var out = '', n = 0;
    for (var i = 0; i < s.length;) {
      var w = charBytes(s, i);
      if (n + w[0] > 15) break;
      out += s.substr(i, w[1]); n += w[0]; i += w[1];
    }
    return out;
  }

  // halow.mesh_select (meshSelectFrom): "auto", "off" or "1"-"4" (any case), or the number 1-4 -> the
  // stored string, or null
  function meshSelectFrom(x) {
    if (x.t === 'n') return x.v === Math.floor(x.v) && x.v >= 1 && x.v <= 4 ? String(x.v) : null;
    if (x.t !== 's') return null;
    var l = asciiLower(cstr(x.v));
    return l === 'auto' || l === 'off' || /^[1-4]$/.test(l) ? l : null;
  }
  // printf("%g") with precision P (6 by default)
  function fmtG(n, P) {
    P = P || 6;
    if (n !== n) return 'nan';
    if (!isFinite(n)) return n > 0 ? 'inf' : '-inf';
    if (n === 0) return '0';
    var ex = n.toExponential(P - 1), at = ex.indexOf('e'), X = parseInt(ex.slice(at + 1), 10), t;
    function trim(m) { return m.indexOf('.') >= 0 ? m.replace(/0+$/, '').replace(/\.$/, '') : m; }
    if (X < -4 || X >= P) {
      t = Math.abs(X);
      return trim(ex.slice(0, at)) + 'e' + (X < 0 ? '-' : '+') + (t < 10 ? '0' : '') + t;
    }
    return trim(n.toFixed(P - 1 - X));
  }
  // cJSON_PrintUnformatted of a parsed node
  function cjsonPrint(x) {
    switch (x.t) {
      case 'z': return 'null';
      case 'b': return x.v ? 'true' : 'false';
      case 's': return JSON.stringify(cstr(x.v));
      case 'n': {
        var n = x.v;
        if (!isFinite(n)) return 'null';
        if (n === Math.floor(n) && Math.abs(n) <= 2147483647) return String(n);
        var g = fmtG(n, 15);
        return Number(g) === n ? g : fmtG(n, 17);
      }
      case 'a': return '[' + x.v.map(cjsonPrint).join(',') + ']';
      default: return '{' + x.k.map(function (k, i) { return JSON.stringify(k) + ':' + cjsonPrint(x.v[i]); }).join(',') + '}';
    }
  }
  // jsonValText: a value as an error message quotes it (a string's text, a number as %g, else the JSON
  // text cut to 20 characters)
  function jsonValText(x) {
    if (x.t === 's') return cstr(x.v);
    if (x.t === 'n') return fmtG(x.v);
    return scpy(cjsonPrint(x), 21);
  }
  // configPreF3Doc: a whole exported document from firmware without F3 (sections, the HaLow keys every
  // version exports, none of the F3-only keys; not fail_s, which F1 ships too)
  function preF3Doc(root) {
    if (!['sys', 'wan', 'wifi', 'halow'].every(function (k) { return isObj(item(root, k, true)); })) return false;
    var h = item(root, 'halow', true);
    return ['mode', 'lan', 'mesh_peers'].every(function (k) { return !!item(h, k, true); }) &&
           !['mesh_gw_id', 'mesh_prio', 'mesh_select', 'mesh_failback_s'].some(function (k) { return !!item(h, k, true); });
  }

  // Every section of root on top of base: type and range checks only (parseInto), then -> {cfg, blen} | {err}.
  // posted: a user's change on top of the running config (POST /api/config), not a saved config.
  function parseInto(root, base, posted) {
    base = fullUplinks(dup(base));
    var c = dup(base), err = '', ok = true, o, s, v, blen = {};
    var legacyGiven = false, ifsGiven = {};
    var msGiven = false, failSGiven = false;   // halow.mesh_select / halow.fail_s in this document

    function getStr(o, k, dst, key, size, lenKey) {
      var x = jstr(o, k);
      if (x === null) return;
      dst[key] = scpy(x, size);
      if (lenKey) blen[lenKey] = slen(x, size);
    }
    function getBool(o, k, dst, key) { var x = item(o, k, true); if (x && x.t === 'b') dst[key] = x.v; }
    // secrets (secretIn / netPassIn / plainSecretIn): a string or absent; posted, "" keeps the value
    function secretIn(o, k, path) {
      var x = item(o, k, true);
      if (!x) return { ok: true, v: null };
      if (x.t !== 's') { err = path + ' must be a string (an encrypted value needs a signed request)'; return { ok: false }; }
      return { ok: true, v: cstr(x.v) };
    }
    function triBool(o, k) { var x = item(o, k, true); return x && x.t === 'b' ? (x.v ? 1 : 0) : -1; }
    function setSecret(dst, key, v, size, lenKey) { dst[key] = scpy(v, size); if (lenKey) blen[lenKey] = slen(v, size); }
    function netPassIn(o, k, openKey, path, openPath, dst, key, size, lenKey) {
      var r = secretIn(o, k, path);
      if (!r.ok) return false;
      var open = triBool(o, openKey);
      if (!posted) {
        if (r.v !== null) setSecret(dst, key, r.v, size, lenKey);
        if (open === 1) setSecret(dst, key, '', size, lenKey);
        return true;
      }
      if (r.v) {
        if (open === 1) { err = openPath + ' is true but ' + path + ' is set: send one of them'; return false; }
        setSecret(dst, key, r.v, size, lenKey);
      } else if (open === 1) {
        setSecret(dst, key, '', size, lenKey);
      } else if (open === 0 && !dst[key]) {
        err = path + ' is required: the network is open now (send a password, or ' + openPath + ' true)';
        return false;
      }
      return true;
    }
    function clearSecretIn(o, k, clearKey, path, clearPath, dst, key, size) {   // lora.link.key + key_clear
      var r = secretIn(o, k, path);
      if (!r.ok) return false;
      if (!posted) { if (r.v !== null) setSecret(dst, key, r.v, size); return true; }
      var clear = triBool(o, clearKey) === 1;
      if (r.v) {
        if (clear) { err = clearPath + ' is true but ' + path + ' is set: send one of them'; return false; }
        setSecret(dst, key, r.v, size);
      } else if (clear) setSecret(dst, key, '', size);
      return true;
    }
    function getNum(o, k, dst, key, lo, hi) {
      var x = item(o, k, true);
      if (!x) return true;
      if (x.t !== 'n' || x.v !== Math.floor(x.v) || x.v < lo || x.v > hi) {
        err = k + ' must be a whole number between ' + lo + ' and ' + hi;
        return false;
      }
      dst[key] = x.v + 0;
      return true;
    }
    function getIp(o, k, dst, key) {
      var x = jstr(o, k);
      if (x === null) return true;
      if (x === '') { dst[key] = '0.0.0.0'; return true; }
      var b = ipParse(x);
      if (!b) { err = 'invalid IPv4 address for ' + k + ': ' + x; return false; }
      dst[key] = b.join('.');
      return true;
    }
    // sys.remote_admin_from (getRemoteFrom): at most 8 "a.b.c.d/n" or "a.b.c.d" (/32), host bits dropped
    function getRemoteFrom(o, dst) {
      var a = item(o, 'remote_admin_from', true);
      if (!a) return true;
      if (a.t !== 'a') { err = 'sys.remote_admin_from must be a list of CIDRs ("a.b.c.d/n")'; return false; }
      if (a.v.length > MAX_REMOTE_FROM) { err = 'sys.remote_admin_from: at most ' + MAX_REMOTE_FROM + ' entries'; return false; }
      var out = [];
      for (var i = 0; i < a.v.length; i++) {
        if (a.v[i].t !== 's') { err = 'sys.remote_admin_from: entries are strings ("a.b.c.d/n")'; return false; }
        var v = cstr(a.v[i].v), sl = v.indexOf('/'), ip = sl >= 0 ? v.slice(0, sl) : v, bits = 32, b = null;
        var good = ip.length > 0 && u8len(ip) < 16 && (sl < 0 || /^[0-9]+$/.test(v.slice(sl + 1)));
        if (good && sl >= 0) { bits = parseInt(v.slice(sl + 1), 10); good = bits <= 32; }
        if (good) good = !!(b = ipParse(ip));
        if (!good) { err = 'sys.remote_admin_from: "' + v + '" is not a CIDR (a.b.c.d/n)'; return false; }
        var n = ((b[0] << 24) | (b[1] << 16) | (b[2] << 8) | b[3]) >>> 0, m = bits ? (0xFFFFFFFF << (32 - bits)) >>> 0 : 0;
        n = (n & m) >>> 0;
        out.push([n >>> 24, (n >>> 16) & 255, (n >>> 8) & 255, n & 255].join('.') + '/' + bits);
      }
      dst.remote_admin_from = out;
      return true;
    }
    // wifi.blocked (getBlocked): at most 32 MAC addresses, repeated ones once
    function getBlocked(o, dst) {
      var a = item(o, 'blocked', true), out = [];
      if (!a) return true;
      if (a.t !== 'a') { err = 'wifi.blocked must be a list of MAC addresses'; return false; }
      if (a.v.length > MAX_WIFI_BLOCKED) { err = 'wifi.blocked: at most ' + MAX_WIFI_BLOCKED + ' devices'; return false; }
      for (var i = 0; i < a.v.length; i++) {
        var m = a.v[i].t === 's' ? cstr(a.v[i].v) : '';
        if (!isMac(m) || !bssidStr(m)) {
          err = 'wifi.blocked: ' + jsonValText(a.v[i]) + " is not a device's MAC address (AA:BB:CC:DD:EE:FF)";
          return false;
        }
        if (out.indexOf(bssidStr(m)) < 0) out.push(bssidStr(m));
      }
      dst.blocked = out;
      return true;
    }
    function lanFromJson(o, l) {
      if (!isObj(o)) return true;
      if (!getIp(o, 'ip', l, 'ip') || !getIp(o, 'mask', l, 'mask') || !getIp(o, 'dhcp_start', l, 'dhcp_start') ||
          !getIp(o, 'dhcp_end', l, 'dhcp_end') || !getNum(o, 'lease_min', l, 'lease_min', 1, 10080))
        return false;
      getBool(o, 'dhcp', l, 'dhcp');
      getBool(o, 'nat', l, 'nat');
      getBool(o, 'isolate', l, 'isolate');
      return true;
    }

    if ((o = item(root, 'sys'))) {
      getStr(o, 'hostname', c.sys, 'hostname', 32);
      getStr(o, 'admin_user', c.sys, 'admin_user', 32);
      var ap = secretIn(o, 'admin_pass', 'sys.admin_pass');
      ok = ap.ok;
      if (ap.v) setSecret(c.sys, 'admin_pass', ap.v, 64, 'admin_pass');   // empty = unchanged (stored or posted)
      getBool(o, 'mgmt_parent_pair', c.sys, 'mgmt_parent_pair');
      getStr(o, 'ntp', c.sys, 'ntp', 64);
      getStr(o, 'tz', c.sys, 'tz', 48);
      getBool(o, 'remote_admin', c.sys, 'remote_admin');
      getBool(o, 'dns_proxy', c.sys, 'dns_proxy');
      getBool(o, 'mdns', c.sys, 'mdns');
      getBool(o, 'share_clients', c.sys, 'share_clients');
      getBool(o, 'auto_update', c.sys, 'auto_update');
      ok = ok && getIp(o, 'dns1', c.sys, 'dns1') && getIp(o, 'dns2', c.sys, 'dns2') &&
           getNum(o, 'wan_watchdog_min', c.sys, 'wan_watchdog_min', 0, 1440) &&
           getNum(o, 'update_hour', c.sys, 'update_hour', 0, 23) && getRemoteFrom(o, c.sys);
    }
    // the uplink part of the "wan" object (uplinksFromJson)
    function uplinksFromJson(o, u) {
      var ifs = item(o, 'ifs', true), i, j, x, w;
      if (ifs && ifs.t !== 'o') { err = 'wan.ifs must be an object'; return false; }
      for (i = 0; ifs && i < ifs.k.length; i++) {
        var m = ifs.v[i];
        if (!(w = wanIfFrom(ifs.k[i]))) { err = "wan.ifs: unknown interface '" + ifs.k[i] + "'"; return false; }
        if (m.t !== 'o') { err = 'wan.ifs.' + ifs.k[i] + ' must be an object'; return false; }
        var t = dup(u.ifs[w]);   // partial members merge into what is there
        getBool(m, 'dhcp', t, 'dhcp');
        if (!getIp(m, 'ip', t, 'ip') || !getIp(m, 'mask', t, 'mask') || !getIp(m, 'gw', t, 'gw') ||
            !getIp(m, 'dns1', t, 'dns1') || !getIp(m, 'dns2', t, 'dns2'))
          return false;
        u.ifs[w] = t;
        ifsGiven[w] = true;
      }
      var ord = item(o, 'order', true);
      if (ord) {
        var listErr = 'wan.order must be a list of interface names (eth, halow, wifi, usb)', seq = [];
        if (ord.t !== 'a') { err = listErr; return false; }
        for (i = 0; i < ord.v.length; i++) {
          x = ord.v[i];
          if (x.t !== 's') { err = listErr; return false; }
          if (!(w = wanIfFrom(cstr(x.v)))) { err = "wan.order: unknown interface '" + cstr(x.v) + "'"; return false; }
          if (seq.indexOf(w) >= 0) { err = "wan.order: '" + cstr(x.v) + "' listed twice"; return false; }
          seq.push(w);
        }
        UL_ORDER.forEach(function (n) { if (seq.indexOf(n) < 0) seq.push(n); });   // the ones left out, in the default order
        u.order = seq;
      }
      if ((x = item(o, 'inet_probe', true))) {
        s = x.t === 's' ? cstr(x.v) : '';
        if ((v = modeFrom(['auto', 'on', 'off'], s)) === null) { err = "wan.inet_probe: unknown value '" + s + "' (auto, on or off)"; return false; }
        u.inet_probe = v;
      }
      if ((x = item(o, 'probe', true))) {
        var good = x.t === 'a' && x.v.length <= 2, pr = ['0.0.0.0', '0.0.0.0'];
        for (j = 0; good && j < x.v.length; j++) {
          var ps = x.v[j].t === 's' ? cstr(x.v[j].v) : null, pb = ps ? ipParse(ps) : null;
          if (ps === null || (ps !== '' && !pb)) good = false;
          else if (pb) pr[j] = pb.join('.');   // "" = unused
        }
        if (!good) { err = 'wan.probe must be a list of up to 2 IPv4 addresses'; return false; }
        u.probe = pr;
      }
      if (!getNum(o, 'probe_s', u, 'probe_s', 2, 10) || !getNum(o, 'fail_n', u, 'fail_n', 1, 10) ||
          !getNum(o, 'ok_n', u, 'ok_n', 1, 10) || !getNum(o, 'failback_s', u, 'failback_s', 0, 3600))
        return false;
      if ((x = item(o, 'wifi_standby', true))) {
        s = x.t === 's' ? cstr(x.v) : '';
        if ((v = modeFrom(['hot', 'cold'], s)) === null) { err = "wan.wifi_standby: unknown value '" + s + "' (hot or cold)"; return false; }
        u.wifi_standby = v;
      }
      return true;
    }

    if (ok && (o = item(root, 'wan'))) {
      UL_KEYS.forEach(function (k) { if (item(o, k, true)) legacyGiven = true; });
      getBool(o, 'dhcp', c.wan, 'dhcp');
      ok = getIp(o, 'ip', c.wan, 'ip') && getIp(o, 'mask', c.wan, 'mask') && getIp(o, 'gw', c.wan, 'gw') &&
           getIp(o, 'dns1', c.wan, 'dns1') && getIp(o, 'dns2', c.wan, 'dns2') && uplinksFromJson(o, c.wan);
    }
    if (ok && (o = item(root, 'eth'))) {
      if ((s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(ETH_MODES, s)) !== null) c.eth.mode = v;
        else { err = "eth.mode: unknown value '" + s + "'"; ok = false; }
      }
      if (ok && item(o, 'chip') && jstr(o, 'chip') === null) { err = 'eth.chip must be a string'; ok = false; }
      if (ok && (s = jstr(o, 'chip')) !== null) {
        if ((v = modeFrom(ETH_CHIPS, s)) !== null) c.eth.chip = v;
        else { err = "eth.chip: unknown value '" + s + "' (auto, w5500 or w5100)"; ok = false; }
      }
      ok = ok && lanFromJson(item(o, 'lan'), c.eth.lan);
      var p = item(o, 'pins');
      if (ok && isObj(p)) {
        ok = getNum(p, 'cs', c.eth.pins, 'cs', -1, 48) && getNum(p, 'sck', c.eth.pins, 'sck', -1, 48) &&
             getNum(p, 'mosi', c.eth.pins, 'mosi', -1, 48) && getNum(p, 'miso', c.eth.pins, 'miso', -1, 48) &&
             getNum(p, 'rst', c.eth.pins, 'rst', -1, 48) && getNum(p, 'int', c.eth.pins, 'int', -1, 48);
      }
      ok = ok && getNum(o, 'spi_mhz', c.eth, 'spi_mhz', 1, 40);
      var spd = ok ? item(o, 'speed') : null;   // "auto", "100", "10" (numbers 0/100/10 too)
      if (spd) {
        if (spd.t === 's' && strcasecmpEq(cstr(spd.v), 'auto')) c.eth.speed = 0;
        else if (spd.t === 's' && (cstr(spd.v) === '100' || cstr(spd.v) === '10')) c.eth.speed = +cstr(spd.v);
        else if (spd.t === 'n' && (spd.v === 0 || spd.v === 10 || spd.v === 100)) c.eth.speed = spd.v;
        else { err = 'eth.speed: use auto, 100 or 10'; ok = false; }
      }
    }
    if (ok && (o = item(root, 'wifi'))) {
      if ((s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(WIFI_MODES, s)) !== null) c.wifi.mode = v;
        else { err = "wifi.mode: unknown value '" + s + "'"; ok = false; }
      }
      getStr(o, 'ap_ssid', c.wifi, 'ap_ssid', 33);
      ok = ok && netPassIn(o, 'ap_pass', 'ap_open', 'wifi.ap_pass', 'wifi.ap_open', c.wifi, 'ap_pass', 65, 'ap_pass');
      getBool(o, 'ap_hidden', c.wifi, 'ap_hidden');
      getStr(o, 'sta_ssid', c.wifi, 'sta_ssid', 33);
      ok = ok && netPassIn(o, 'sta_pass', 'sta_open', 'wifi.sta_pass', 'wifi.sta_open', c.wifi, 'sta_pass', 65);
      ok = ok && getNum(o, 'ap_channel', c.wifi, 'ap_channel', 1, WIFI_MAX_CHANNEL) &&
           getNum(o, 'ap_max_clients', c.wifi, 'ap_max_clients', 1, 10) &&
           getNum(o, 'tx_power_qdbm', c.wifi, 'tx_power_qdbm', 0, 84) &&
           lanFromJson(item(o, 'lan'), c.wifi.lan) && getBlocked(o, c.wifi);
    }
    if (ok && (o = item(root, 'halow'))) {
      if ((s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(HALOW_MODES, s)) !== null) c.halow.mode = v;
        else { err = "halow.mode: unknown value '" + s + "'"; ok = false; }
      }
      getStr(o, 'region', c.halow, 'region', 8);
      c.halow.region = asciiUpper(c.halow.region);
      getStr(o, 'ssid', c.halow, 'ssid', 33);
      ok = ok && netPassIn(o, 'pass', 'open', 'halow.pass', 'halow.open', c.halow, 'pass', 65, 'halow_pass');
      getBool(o, 'ap_isolate', c.halow, 'ap_isolate');
      ok = ok && getNum(o, 'channel', c.halow, 'channel', 0, 255) && getNum(o, 'bw', c.halow, 'bw', 0, 8) &&
           getNum(o, 'max_stas', c.halow, 'max_stas', 1, 8) && getNum(o, 'tx_power_dbm', c.halow, 'tx_power_dbm', 0, 36) &&
           getNum(o, 'beacon_tu', c.halow, 'beacon_tu', 0, 10000) &&
           getNum(o, 'dtim', c.halow, 'dtim', 0, 1) && lanFromJson(item(o, 'lan'), c.halow.lan);
      var peers = item(o, 'mesh_peers');
      if (ok && peers && peers.t === 'a') {
        for (var i = 0; i < 4; i++) {
          var pv = peers.v[i];
          c.halow.mesh_peers[i] = pv && pv.t === 's' ? scpy(pv.v, 18) : '';
        }
      }
      // Several BASEs: a list replaces all its entries, the missing ones become empty
      var bl = item(o, 'bases'), nl = item(o, 'base_names'), b, list;
      if (ok && bl) {
        if (!baseList(bl)) { err = 'halow.bases must be an array of up to ' + HLR_BASES + ' BSSID strings'; ok = false; }
        for (b = 0, list = []; ok && b < HLR_BASES; b++) {
          var bs = bl.v[b] ? cstr(bl.v[b].v) : '';
          if (bs && (!isMac(bs) || !bssidStr(bs))) {
            err = 'HaLow BASE ' + (b + 1) + ': BSSID must look like AA:BB:CC:DD:EE:FF (unicast, not all zero)';
            ok = false;
          }
          list.push(bssidStr(bs));
        }
        if (ok) c.halow.bases = list;
      }
      if (ok && nl) {
        if (!baseList(nl)) { err = 'halow.base_names must be an array of up to ' + HLR_BASES + ' strings'; ok = false; }
        for (b = 0, list = []; ok && b < HLR_BASES; b++) list.push(baseName(nl.v[b] ? nl.v[b].v : ''));
        if (ok) c.halow.base_names = list;
      }
      getBool(o, 'bases_only', c.halow, 'bases_only');
      getBool(o, 'failback', c.halow, 'failback');
      ok = ok && getNum(o, 'fail_s', c.halow, 'fail_s', 20, 600);
      failSGiven = !!item(o, 'fail_s', true);
      // several gateways on one mesh (parsed and range-checked on every backend, inert on Morse)
      ok = ok && getNum(o, 'mesh_gw_id', c.halow, 'mesh_gw_id', 0, 4) && getNum(o, 'mesh_prio', c.halow, 'mesh_prio', 1, 9) &&
           getNum(o, 'mesh_failback_s', c.halow, 'mesh_failback_s', 0, 3600);
      var ms = item(o, 'mesh_select', true);
      msGiven = !!ms;
      if (ok && ms) {
        if ((v = meshSelectFrom(ms)) !== null) c.halow.mesh_select = v;
        else { err = "halow.mesh_select: unknown value '" + jsonValText(ms) + "' (auto, off or a gateway number 1-4)"; ok = false; }
      }
    }
    if (ok && (o = item(root, 'usb'))) {
      if (!isObj(o)) { err = 'usb must be an object'; ok = false; }
      if (ok && item(o, 'mode') && jstr(o, 'mode') === null) { err = 'usb.mode must be a string'; ok = false; }
      if (ok && (s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(USB_MODES, s)) !== null) c.usb.mode = v;
        else { err = "usb.mode: unknown value '" + s + "' (off, lan or wan)"; ok = false; }
      }
      if (ok) getBool(o, 'offer_gateway', c.usb, 'offer_gateway');
      if (ok) getBool(o, 'wan_admin', c.usb, 'wan_admin');
      ok = ok && lanFromJson(item(o, 'lan'), c.usb.lan);
    }
    if (ok && (o = item(root, 'lora'))) {
      var L = c.lora;
      if (!isObj(o)) { err = 'lora must be an object'; ok = false; }
      if (ok) getBool(o, 'enabled', L, 'enabled');
      if (ok && item(o, 'mode') && jstr(o, 'mode') === null) { err = 'lora.mode must be a string'; ok = false; }
      if (ok && (s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(LORA_MODES, s)) !== null) L.mode = v;
        else { err = "lora.mode: unknown value '" + s + "' (ping, link or meshcore)"; ok = false; }
      }
      ok = ok && getNum(o, 'freq_khz', L, 'freq_khz', 0, 960000) && getNum(o, 'tx_dbm', L, 'tx_dbm', -9, 22) &&
           getNum(o, 'sf', L, 'sf', 5, 12) && getNum(o, 'bw_khz', L, 'bw_khz', 125, 500) &&
           getNum(o, 'cr', L, 'cr', 5, 8) && getNum(o, 'sync_word', L, 'sync_word', 0, 255) &&
           getNum(o, 'spi_mhz', L, 'spi_mhz', 1, 16) && getNum(o, 'irq_dio', L, 'irq_dio', 5, 11);
      if (ok && L.freq_khz && L.freq_khz < 150000) { err = 'lora.freq_khz must be 0 (auto) or a frequency in kHz'; ok = false; }
      var lp = item(o, 'pins');
      if (ok && isObj(lp)) {
        ok = ['nss', 'rst', 'busy', 'irq', 'sck', 'mosi', 'miso', 'rxen'].every(function (k) { return getNum(lp, k, L.pins, k, -1, 48); });
      }
      var ll = item(o, 'link');
      if (ok && ll && !isObj(ll)) { err = 'lora.link must be an object'; ok = false; }
      if (ok && ll) {
        ok = getNum(ll, 'flrc_kbps', L.link, 'flrc_kbps', 260, 2600) && getNum(ll, 'beacon_s', L.link, 'beacon_s', 5, 600);
        ok = ok && clearSecretIn(ll, 'key', 'key_clear', 'lora.link.key', 'lora.link.key_clear', L.link, 'key', 33);
        if (ok && item(ll, 'modem')) {
          var mv = jstr(ll, 'modem');
          if (mv === 'auto' || mv === 'flrc' || mv === 'lora') L.link.modem = mv;
          else { err = 'lora.link.modem must be auto, flrc or lora'; ok = false; }
        }
        getBool(ll, 'remote_cmds', L.link, 'remote_cmds');
      }
      var lm = item(o, 'meshcore');
      if (ok && lm && !isObj(lm)) { err = 'lora.meshcore must be an object'; ok = false; }
      if (ok && lm) {
        var M = L.meshcore;
        ok = getNum(lm, 'freq_khz', M, 'freq_khz', 0, 960000) && getNum(lm, 'sf', M, 'sf', 0, 12) &&
             getNum(lm, 'cr', M, 'cr', 0, 8) && getNum(lm, 'advert_h', M, 'advert_h', 0, 168);
        var bwi = item(lm, 'bw_khz', true);
        if (ok && bwi) {
          var bv = bwi.t === 'n' ? bwi.v : -1;
          if (bv !== 0 && bv !== 62.5 && bv !== 125 && bv !== 250 && bv !== 500) { err = 'lora.meshcore.bw_khz must be 0 (preset), 62.5, 125, 250 or 500'; ok = false; }
          else M.bw_khz = bv;
        }
        if (ok && M.freq_khz && M.freq_khz < 150000) { err = 'lora.meshcore.freq_khz must be 0 (preset) or a frequency in kHz'; ok = false; }
        if (ok && ((M.sf && M.sf < 5) || (M.cr && M.cr < 5))) { err = 'lora.meshcore: sf must be 0 (preset) or 5-12, cr 0 (preset) or 5-8'; ok = false; }
        getBool(lm, 'bridge', M, 'bridge');
        getStr(lm, 'name', M, 'name', 24);
      }
    }
    if (ok && (o = item(root, 'gps'))) {
      var G = c.gps;
      if (!isObj(o)) { err = 'gps must be an object'; ok = false; }
      if (ok) getBool(o, 'enabled', G, 'enabled');
      ok = ok && getNum(o, 'baud', G, 'baud', 0, 460800);
      if (ok) getBool(o, 'set_clock', G, 'set_clock');
      var gp = item(o, 'pins');
      if (ok && gp && !isObj(gp)) { err = 'gps.pins must be an object'; ok = false; }
      if (ok && gp) ok = getNum(gp, 'rx', G.pins, 'rx', -1, 48) && getNum(gp, 'tx', G.pins, 'tx', -1, 48) &&
                         getNum(gp, 'en', G.pins, 'en', -1, 48);
      if (ok) getBool(o, 'en_high', G, 'en_high');
    }
    if (ok && (o = item(root, 'battery'))) {
      var Bt = c.battery;
      if (!isObj(o)) { err = 'battery must be an object'; ok = false; }
      ok = ok && getNum(o, 'pin', Bt, 'pin', -1, 48) && getNum(o, 'ctrl_pin', Bt, 'ctrl_pin', -1, 48);
      if (ok) getBool(o, 'ctrl_high', Bt, 'ctrl_high');
      var dvi = ok ? item(o, 'divider', true) : null;
      if (ok && dvi) {
        var dvv = dvi.t === 'n' ? dvi.v : -1;
        if (dvv < 1 || dvv > 20) { err = 'battery.divider must be 1.00-20.00'; ok = false; }
        else Bt.divider = Math.round(dvv * 100) / 100;
      }
    }
    if (ok && (o = item(root, 'display'))) {
      if (!c.display) c.display = displayDefaults();
      var D = c.display;
      if (!isObj(o)) { err = 'display must be an object'; ok = false; }
      if (ok) { getBool(o, 'enabled', D, 'enabled'); getBool(o, 'flip', D, 'flip'); }
      ok = ok && getNum(o, 'brightness', D, 'brightness', 1, 100) && getNum(o, 'sleep_s', D, 'sleep_s', 0, 3600) &&
           getNum(o, 'page_s', D, 'page_s', 0, 60) && getNum(o, 'refresh_s', D, 'refresh_s', 2, 60) && getNum(o, 'spi_mhz', D, 'spi_mhz', 1, 40);
      var dpn = ok ? item(o, 'pins') : null;
      if (ok && dpn && !isObj(dpn)) { err = 'display.pins must be an object'; ok = false; }
      if (ok && dpn) ok = getNum(dpn, 'sck', D.pins, 'sck', -1, 48) && getNum(dpn, 'mosi', D.pins, 'mosi', -1, 48) &&
                          getNum(dpn, 'cs', D.pins, 'cs', -1, 48) && getNum(dpn, 'dc', D.pins, 'dc', -1, 48) &&
                          getNum(dpn, 'rst', D.pins, 'rst', -1, 48) && getNum(dpn, 'en', D.pins, 'en', -1, 48) &&
                          getNum(dpn, 'bl', D.pins, 'bl', -1, 48);
      var dpg = ok ? item(o, 'pages') : null;
      if (ok && dpg) {
        var np = dpg.t === 'a' ? dpg.v.length : -1;
        if (np < 1 || np > MAX_DISPLAY_PAGES) { err = 'display.pages must be a list of 1-' + MAX_DISPLAY_PAGES + ' pages'; ok = false; }
        var pages = [];
        for (var q = 0; ok && q < np; q++) {
          var po = dpg.v[q], where = 'display.pages[' + (q + 1) + ']', pg = { title: '', size: 1, labels: true, items: [] };
          if (!isObj(po)) { err = where + ' must be an object'; ok = false; break; }
          var tt = item(po, 'title');
          if (tt && (tt.t !== 's' || u8len(cstr(tt.v)) > DISPLAY_TITLE_MAX)) { err = where + '.title must be text of up to ' + DISPLAY_TITLE_MAX + ' characters'; ok = false; break; }
          if (tt) pg.title = cstr(tt.v);
          if (!getNum(po, 'size', pg, 'size', 1, 3)) { err = where + ': ' + err; ok = false; break; }
          getBool(po, 'labels', pg, 'labels');
          var it = item(po, 'items'), m = it && it.t === 'a' ? it.v.length : -1;
          if (m < 0 || m > MAX_DISPLAY_ITEMS) { err = where + '.items must be a list of up to ' + MAX_DISPLAY_ITEMS + ' items'; ok = false; break; }
          for (var z = 0; z < m; z++) {
            var iv = it.v[z], nm = iv.t === 's' ? cstr(iv.v) : null;
            if (nm === null || DISPLAY_ITEMS.indexOf(nm) < 0) { err = where + ".items: unknown item '" + (nm === null ? '?' : nm) + "'"; ok = false; break; }
            pg.items.push(nm);
          }
          pages.push(pg);
        }
        if (ok) D.pages = pages;
      }
    }
    if (ok && (o = item(root, 'port_forwards')) && o.t === 'a') {
      var n = o.v.length;
      if (n > MAX_PORT_FORWARDS) { err = 'too many port forwards (max ' + MAX_PORT_FORWARDS + ')'; ok = false; }
      c.port_forwards = [];
      for (var r = 0; ok && r < n; r++) {
        var ro = o.v[r];
        var pf = { enabled: true, name: '', proto: 'tcp', ext_port: 0, ip: '0.0.0.0', port: 0 };
        getBool(ro, 'enabled', pf, 'enabled');
        getStr(ro, 'name', pf, 'name', 24);
        var proto = jstr(ro, 'proto');
        if (proto !== null && !strcasecmpEq(proto, 'tcp') && !strcasecmpEq(proto, 'udp')) {
          err = 'port forward: proto must be tcp or udp'; ok = false; break;
        }
        pf.proto = proto !== null && strcasecmpEq(proto, 'udp') ? 'udp' : 'tcp';
        ok = getNum(ro, 'ext_port', pf, 'ext_port', 0, 65535) && getNum(ro, 'port', pf, 'port', 0, 65535) &&
             getIp(ro, 'ip', pf, 'ip');
        c.port_forwards.push(pf);
      }
    }

    // Which uplink block the legacy wan keys address, now that the modes and order are final.
    // Old tools send only the legacy keys, meaning the primary.
    var p = primaryOf(c);
    // the running config's legacy block is the USB uplink's, also after the unit had no uplink for a while (1.10.2)
    var wanBlockIsUsb = function (b) {
      var q = primaryOf(b);
      return q !== 'none' ? q === 'usb' : !b.wan.dhcp && sameAddr(b.wan, b.wan.ifs.usb);
    };
    if (ok && p !== 'none' && !ifsGiven[p]) {
      if (legacyGiven) { if (p === 'usb' || !wanBlockIsUsb(base) || !sameAddr(c.wan, base.wan)) c.wan.ifs[p] = addrOf(c.wan); }
      // a single-WAN config moved to another interface: its one address block moves along (not
      // when the old WAN stays on as a second uplink: it keeps that block). Never onto the USB
      // uplink: a static block left from another WAN would put it outside the USB host's subnet.
      else if (p !== 'usb' && p !== primaryOf(base) && uplinksOf(base).length <= 1 && uplinksOf(c).length === 1 && !wanBlockIsUsb(base)) c.wan.ifs[p] = addrOf(base.wan);
    } else if (ok && p !== 'none' && legacyGiven && posted) {
      // Both given (a whole document): the legacy keys copy wan.ifs.<primary>. Compared with the
      // running config: a changed copy beside an unchanged wan.ifs.<primary> is the primary's new
      // block; a single WAN moved with neither copy changed takes the old WAN's block along (the
      // 1.2.0 page, a read-modify-write script); with both changed, each field is taken from where
      // it changed, and one changed differently in both is refused. (A saved config: wan.ifs wins.)
      var u = c.wan.ifs[p], uw = base.wan.ifs[p];
      if (p !== primaryOf(base) && uplinksOf(base).length <= 1 && uplinksOf(c).length === 1 &&
          sameAddr(c.wan, base.wan) && sameAddr(u, uw)) {
        if (p !== 'usb' && !wanBlockIsUsb(base)) c.wan.ifs[p] = addrOf(base.wan);   // the one WAN moved, neither copy changed (USB's block stays USB's, as above)
      } else if (!sameAddr(c.wan, base.wan) && sameAddr(u, uw)) {
        c.wan.ifs[p] = addrOf(c.wan);   // only the copy changed
      } else if (!sameAddr(c.wan, base.wan)) {   // both changed
        for (var f = 0; ok && f < UL_KEYS.length; f++) {
          var k = UL_KEYS[f];
          if (sameField(k, c.wan[k], base.wan[k]) || sameField(k, c.wan[k], u[k])) continue;   // the copy is unchanged, or agrees
          if (!sameField(k, u[k], uw[k])) {
            err = 'wan.' + k + ' and wan.ifs.' + p + '.' + k +
                  " disagree (the top-level wan keys are a copy of the primary uplink's): change only one of them";
            ok = false;
          } else u[k] = c.wan[k];
        }
      }
    }
    if (ok && p === 'none' && legacyGiven && !ifsGiven.eth && !ifsGiven.wifi && !ifsGiven.halow && !ifsGiven.usb)
      UL_ORDER.forEach(function (w) { if (w !== 'usb') c.wan.ifs[w] = addrOf(c.wan); });   // no uplink yet: keep the block for later (not for USB, as the move-along above)
    if (ok && p !== 'none') UL_KEYS.forEach(function (k) { c.wan[k] = c.wan.ifs[p][k]; });
    // A whole document from firmware without F3 (a 1.2 backup, a 1.2 saved config): every F3 key it
    // lacks takes its default, as a factory unit would have
    if (ok && preF3Doc(root)) {
      c.halow.mesh_gw_id = 0; c.halow.mesh_prio = 5; c.halow.mesh_failback_s = 60; c.halow.mesh_select = 'auto';
      if (!failSGiven) c.halow.fail_s = 40;
    }
    // Demote: a document that keeps or makes a mesh point and does not mention mesh_select is never
    // rejected for it (1.2 accepted it); posted or not, judged on the resulting config
    if (ok && !msGiven && c.halow.mode === 'mesh_point' && (!c.sys.dns_proxy || hasEnabledUdpForward(c, MESHGW_PORT)))
      c.halow.mesh_select = 'off';
    return ok ? { cfg: c, blen: blen } : { err: err };
  }

  function parseTree(root, base, board, backend, posted) {
    if (!root) return { err: 'malformed JSON' };
    if (root.t !== 'o') return { err: 'config must be a JSON object' };
    var r = parseInto(root, base, posted), err;
    if (r.err) return r;
    return (err = validate(r.cfg, board, r.blen, backend)) ? { err: err } : { cfg: r.cfg };
  }

  function configParse(text, base, board, backend, posted) {
    return parseTree(cjsonParse(text), base, board, backend, posted);
  }

  // ---- boot-time repair (configRepair / configLoad) ----

  function hasSharePortForward(root) {
    var pf = item(root, 'port_forwards');
    if (!pf || pf.t !== 'a') return false;
    return pf.v.some(function (r) {
      var en = item(r, 'enabled', true), ext = item(r, 'ext_port', true), proto = jstr(r, 'proto');
      return !(en && en.t === 'b' && en.v === false) && proto !== null && strcasecmpEq(proto, 'udp') &&
             !!ext && ext.t === 'n' && ext.v === 5356;
    });
  }

  // section `name` of a config tree (case-insensitive), created or replaced when missing or not an object
  function jsonSection(root, name) {
    var o = item(root, name);
    if (!isObj(o)) { delItem(root, name); o = addItem(root, name, { t: 'o', k: [], v: [] }); }
    return o;
  }
  function jsonSet(o, key, v) { delItem(o, key, true); addItem(o, key, v); }

  // jsonMeshGwId: the gateway number of a tree that makes a numbered mesh gateway (Heltec only), else 0
  function jsonMeshGwId(root, backend) {
    var h = item(root, 'halow'), m = isObj(h) ? jstr(h, 'mode') : null, id = isObj(h) ? item(h, 'mesh_gw_id', true) : null;
    if (!meshGwMax(backend) || m === null || modeFrom(HALOW_MODES, m) !== 'mesh_gw' || !id || id.t !== 'n') return 0;
    return id.v === Math.floor(id.v) && id.v >= 1 && id.v <= 4 ? id.v : 0;
  }
  // meshFill (Fill(k)): halow.lan becomes mesh gateway k's; a.b.c from the stored halow.lan.ip if it
  // parses, else 192.168.150; the other lan keys stay
  function meshFill(root, k) {
    var l = jsonSection(jsonSection(root, 'halow'), 'lan'), ip = jstr(l, 'ip'), a = [192, 168, 150], b = ip !== null ? ipParse(ip) : null;
    if (b) a = b.slice(0, 3);
    var sl = meshSlice(k);
    function host(d) { return { t: 's', v: a.join('.') + '.' + d }; }
    jsonSet(l, 'ip', host(k));
    jsonSet(l, 'mask', { t: 's', v: '255.255.255.0' });
    jsonSet(l, 'dhcp', { t: 'b', v: true });
    jsonSet(l, 'dhcp_start', host(sl[0]));
    jsonSet(l, 'dhcp_end', host(sl[1]));
    jsonSet(l, 'nat', { t: 'b', v: true });
  }
  // disableUdpForward: every enabled UDP forward of port in a tree is turned off
  function disableUdpForward(root, port) {
    var pf = item(root, 'port_forwards');
    if (!pf || pf.t !== 'a') return;
    pf.v.forEach(function (r) {
      var en = item(r, 'enabled', true), ext = item(r, 'ext_port', true), proto = jstr(r, 'proto');
      if (!(en && en.t === 'b' && en.v === false) && proto !== null && strcasecmpEq(proto, 'udp') && ext && ext.t === 'n' && ext.v === port)
        jsonSet(r, 'enabled', { t: 'b', v: false });
    });
  }

  function configRepair(text, def, board, backend) {
    var root = cjsonParse(text);
    if (!root) return { err: 'malformed JSON' };
    var fixed = '', res = null, err = '', gk4 = 0;   // gk4: step 4's numbered mesh gateway
    var what = ['', 'port forwards removed', 'Ethernet turned off', 'LAN/WAN addressing reset to defaults',
                'reset to defaults, HaLow/Wi-Fi AP/admin settings kept'];
    for (var step = 0; step <= 4 && !res; step++) {
      if (step === 0) {
        if (hasSharePortForward(root)) {
          jsonSet(jsonSection(root, 'sys'), 'share_clients', { t: 'b', v: false });
          fixed = 'client-list sharing turned off (UDP 5356 is port-forwarded)';
        }
        // channels 12-13 were accepted before, but the AP never started on them
        var w0 = item(root, 'wifi');
        var ch = isObj(w0) ? item(w0, 'ap_channel', true) : null;
        if (ch && ch.t === 'n' && ch.v > WIFI_MAX_CHANNEL && ch.v <= 13) {
          if (fixed) fixed += ', ';
          fixed += 'Wi-Fi AP channel ' + Math.trunc(ch.v) + ' changed to ' + WIFI_MAX_CHANNEL;
          replaceItem(w0, 'ap_channel', { t: 'n', v: WIFI_MAX_CHANNEL }, true);
        }
        // A USB uplink this build does not run (a Heltec build's config on a Morse build): USB goes
        // back to this board's default mode, the XIAO's USB LAN (its management path), else off
        var us = item(root, 'usb'), um = isObj(us) ? jstr(us, 'mode') : null;
        var umv = um !== null ? modeFrom(USB_MODES, um) : null;
        if (umv !== null && !usbModeAllowed(backend, umv)) {
          jsonSet(us, 'mode', { t: 's', v: def.usb.mode });
          if (fixed) fixed += ', ';
          fixed += 'USB set to ' + def.usb.mode + ' (the USB uplink needs the Heltec HaLow backend)';
        }
        // uplink rules, judged on the parsed modes (a missing key means the default one)
        var t = parseInto(root, def).cfg;
        if (t) {
          var ul = uplinksOf(t), wans = ul.length;
          // More uplinks than this firmware runs (only one-uplink Morse firmware gets here): keep
          // HaLow, else the first in wan.order.
          if (wans > maxUplinks(backend)) {
            var keep = isUplink(t, 'halow') ? 'halow' : ul[0];
            ul.forEach(function (x) {   // Wi-Fi stays an AP, USB goes to this board's default (the XIAO's USB LAN), the rest off
              if (x !== keep) jsonSet(jsonSection(root, x), 'mode', { t: 's', v: x === 'wifi' ? 'ap' : x === 'usb' ? def.usb.mode : 'off' });
            });
            wans = 1;
            if (fixed) fixed += ', ';
            fixed += 'kept only the ' + UL_LABEL[keep] + ' uplink (this firmware supports one)';
          }
          if (wans > 1 && !t.sys.dns_proxy) {
            jsonSet(jsonSection(root, 'sys'), 'dns_proxy', { t: 'b', v: true });
            if (fixed) fixed += ', ';
            fixed += 'DNS proxy turned on (needed with several uplinks)';
          }
          // A HaLow client with BASEs listed: the DNS proxy (unless the rule above already turned it
          // on) and a WAN watchdog long enough for a move between BASEs
          if (t.halow.mode === 'sta' && halowBases(t)) {
            var wdMin = baseWdMinMinutes(t);
            if (!t.sys.dns_proxy && wans <= 1) {
              jsonSet(jsonSection(root, 'sys'), 'dns_proxy', { t: 'b', v: true });
              if (fixed) fixed += ', ';
              fixed += 'DNS proxy turned on (needed with several BASEs)';
            }
            if (t.sys.wan_watchdog_min && t.sys.wan_watchdog_min < wdMin) {
              jsonSet(jsonSection(root, 'sys'), 'wan_watchdog_min', { t: 'n', v: wdMin });
              if (fixed) fixed += ', ';
              fixed += 'WAN watchdog raised to ' + wdMin + ' min (needed with several BASEs)';
            }
          }
          // several gateways on one mesh (Heltec only)
          var f2Proxy = wans > 1 && !t.sys.dns_proxy;   // the uplink rule above turned the proxy on
          var addFix = function (what) { fixed += (fixed ? ', ' : '') + what; };
          if (meshGwMax(backend) && meshGwNumbered(t)) {
            var gk0 = t.halow.mesh_gw_id;
            if (meshGwLanErr(t)) {
              meshFill(root, gk0);
              addFix('HaLow LAN set to mesh gateway ' + gk0 + "'s address and pool");
            }
            if (!t.sys.dns_proxy && !f2Proxy) {
              jsonSet(jsonSection(root, 'sys'), 'dns_proxy', { t: 'b', v: true });
              addFix('DNS proxy turned on (needed by several mesh gateways)');
            }
            if (hasEnabledUdpForward(t, MESHGW_PORT)) {
              disableUdpForward(root, MESHGW_PORT);
              addFix('port forward on UDP 5357 disabled (mesh gateway announcements)');
            }
          }
          // a following point with an explicit mesh_select (a config without it is demoted by the parse)
          if (meshGwMax(backend) && meshPointFollows(t)) {
            var fwd = hasEnabledUdpForward(t, MESHGW_PORT), noProxy = !t.sys.dns_proxy && !f2Proxy;
            if (fwd || noProxy) {
              jsonSet(jsonSection(root, 'halow'), 'mesh_select', { t: 's', v: 'off' });
              addFix(fwd ? 'gateway selection turned off on this mesh point (UDP 5357 is port-forwarded)'
                         : 'gateway selection turned off on this mesh point (it needs the DNS proxy)');
            }
          }
          // LoRa: a stored setting that does not validate turns LoRa off instead of costing other
          // settings in steps 1-4
          var el = t.lora.enabled ? loraValidate(t, board) : '';
          if (el) {
            jsonSet(jsonSection(root, 'lora'), 'enabled', { t: 'b', v: false });
            addFix('LoRa turned off (' + el + ')');
          }
        }
        if (!fixed) continue;
      }
      if (step === 1) delItem(root, 'port_forwards');
      if (step === 2) {
        var e = item(root, 'eth');
        if (e) { delItem(e, 'pins'); delItem(e, 'lan'); replaceItem(e, 'mode', { t: 's', v: 'off' }); }
      }
      if (step === 3) {
        var gk3 = jsonMeshGwId(root, backend);   // a numbered mesh gateway gets its own address and pool instead
        ['eth', 'wifi', 'halow', 'usb'].forEach(function (k) { var o = item(root, k); if (o && !(gk3 && k === 'halow')) delItem(o, 'lan'); });
        if (gk3) meshFill(root, gk3);
        delItem(root, 'wan');
      }
      if (step === 4) {
        var keep = { t: 'o', k: [], v: [] };
        var h = item(root, 'halow'), w = item(root, 'wifi'), s = item(root, 'sys'), x;
        if (h) {
          var hk = addItem(keep, 'halow', { t: 'o', k: [], v: [] });
          ['mode', 'region', 'ssid', 'pass', 'channel', 'bw'].forEach(function (k) { if ((x = item(h, k))) addItem(hk, k, dup(x)); });
          // the BASE list too, so a remote keeps to its BASEs: an invalid, zero or repeated entry
          // becomes empty (the names, bases_only, failback and fail_s go back to their defaults)
          var bl = item(h, 'bases');
          if (bl && bl.t === 'a') {
            var bk = addItem(hk, 'bases', { t: 'a', v: [] }), kept = [];
            for (var b = 0; b < HLR_BASES; b++) {
              var bv = bl.v[b], bs = bv && bv.t === 's' ? cstr(bv.v) : '';
              bs = isMac(bs) && kept.indexOf(bssidStr(bs)) < 0 ? bssidStr(bs) : '';
              if (bs) kept.push(bs);
              bk.v.push({ t: 's', v: bs });
            }
          }
          // the mesh gateway keys, each only with a valid type and range (fail_s goes back to its default)
          [['mesh_gw_id', 0, 4], ['mesh_prio', 1, 9], ['mesh_failback_s', 0, 3600]].forEach(function (r) {
            var mv = item(h, r[0], true);
            if (mv && mv.t === 'n' && mv.v === Math.floor(mv.v) && mv.v >= r[1] && mv.v <= r[2]) addItem(hk, r[0], dup(mv));
          });
          var msv = item(h, 'mesh_select', true);
          if (msv && meshSelectFrom(msv) !== null) addItem(hk, 'mesh_select', dup(msv));
        }
        if (w) {
          var wk = addItem(keep, 'wifi', { t: 'o', k: [], v: [] });
          addItem(wk, 'mode', { t: 's', v: 'ap' });
          ['ap_ssid', 'ap_pass'].forEach(function (k) { if ((x = item(w, k))) addItem(wk, k, dup(x)); });
        }
        if (s) {
          var sk = addItem(keep, 'sys', { t: 'o', k: [], v: [] });
          ['hostname', 'admin_user', 'admin_pass'].forEach(function (k) { if ((x = item(s, k))) addItem(sk, k, dup(x)); });
        }
        // a HaLow client/mesh point is the WAN: make sure no other interface competes
        var ek = addItem(keep, 'eth', { t: 'o', k: [], v: [] });
        var hmItem = h ? item(h, 'mode') : null;
        var hm = hmItem && hmItem.t === 's' ? cstr(hmItem.v) : '';
        if (backend === 'morse') {   // the Morse backend: an AP / mesh role becomes a client of the same network
          if (hm !== 'off') {
            var hk2 = item(keep, 'halow');
            if (!hk2) hk2 = addItem(keep, 'halow', { t: 'o', k: [], v: [] });
            delItem(hk2, 'mode');
            addItem(hk2, 'mode', { t: 's', v: 'sta' });
            hm = 'sta';
          }
        }
        addItem(ek, 'mode', { t: 's', v: hm === 'sta' || hm === 'mesh_point' ? 'off' : 'wan' });
        // a numbered mesh gateway: its address and pool on the stored HaLow subnet (192.168.150 if
        // that one does not validate, see below), and the DNS proxy (never on Morse)
        gk4 = jsonMeshGwId(keep, backend);
        if (gk4) {
          var hl = h ? item(h, 'lan') : null, sip = isObj(hl) ? jstr(hl, 'ip') : null;
          if (sip !== null) jsonSet(jsonSection(jsonSection(keep, 'halow'), 'lan'), 'ip', { t: 's', v: sip });
          meshFill(keep, gk4);
          jsonSet(jsonSection(keep, 'sys'), 'dns_proxy', { t: 'b', v: true });
        }
        if (board === 'xiao') {
          var hk3 = item(keep, 'halow');
          var rg = hk3 ? item(hk3, 'region') : null;
          if (rg && (rg.t !== 's' || !regionAllowed(board, cstr(rg.v)))) delItem(hk3, 'region');
          delItem(keep, 'wifi');
          addItem(keep, 'wifi', { t: 'o', k: ['mode'], v: [{ t: 's', v: 'off' }] });
          addItem(keep, 'usb', { t: 'o', k: ['mode'], v: [{ t: 's', v: 'lan' }] });
        }
        root = keep;
      }
      var r = parseTree(dup(root), def, board, backend);
      if (!r.cfg && step === 4 && gk4) {
        // the stored HaLow subnet clashes with the defaults: mesh gateway gk4's address on 192.168.150
        delItem(jsonSection(jsonSection(root, 'halow'), 'lan'), 'ip');
        meshFill(root, gk4);
        r = parseTree(dup(root), def, board, backend);
      }
      if (r.cfg) {
        var done = step === 0 ? fixed : what[step];
        if (step >= 1 && step <= 3 && fixed) done += ', ' + fixed;
        res = { cfg: r.cfg, warning: '; repaired: ' + done };
      } else err = r.err;
    }
    return res || { err: err };
  }

  // configLoad() for a saved config text: {cfg, warning}
  function loadSavedConfig(text, board, backend) {
    board = boardOf(board);
    backend = backendOf(board, backend);
    var def = defaults(board, backend);
    if (text == null || text === '') return { cfg: def, warning: '' };
    if (typeof text !== 'string') text = JSON.stringify(text);
    var r = configParse(text, def, board, backend);
    if (r.cfg) return { cfg: r.cfg, warning: '' };
    var warning = 'Saved settings failed validation (' + r.err + ')';
    var rep = configRepair(text, def, board, backend);
    if (rep.cfg) return { cfg: rep.cfg, warning: warning + rep.warning };
    return { cfg: defaults(board, backend), warning: warning + '; could not be repaired, factory defaults are in use' };
  }

  // ---- public API ----

  HLR.defaults = function (board, backend) { return defaults(board, backend); };
  HLR.sampleConfig = function (board, world) { return sampleConfig(board, world); };
  HLR.usbDefaultThird = function (mac) { return usbDefaultThird(mac); };
  HLR.sampleMac = function (board) { return SAMPLE_MAC[boardOf(board)]; };
  HLR.publicConfig = function (cfg) { return toJson(cfg, false); };
  HLR.exportConfig = function (cfg) { return toJson(cfg, true); };

  // POST /api/config: parsed and validated on top of the running config (configSaveJson)
  HLR.applyConfig = function (cfg, bodyText, board, backend) {
    board = boardOf(board);
    var base = toJson(canon(cfg, board), true);
    var text = typeof bodyText === 'string' ? bodyText : bodyText == null ? '' : JSON.stringify(bodyText);
    var r = configParse(text, base, board, backend, true);
    if (!r.cfg) return { ok: false, status: 400, error: r.err };
    return { ok: true, cfg: toJson(r.cfg, true) };
  };

  // sys.config_warning: non-empty only when this config would fail validation at boot. Pass the
  // board; without it the board is not guessed (a guess can mistake an RC32 config for a XIAO one)
  // and the permissive rc32 rules are used, so a config any board accepted gives ''.
  HLR.configWarning = function (cfg, board, backend) {
    if (!cfg) return '';
    board = boardOf(board);
    return loadSavedConfig(JSON.stringify(toJson(cfg, true)), board, backend).warning;
  };

  HLR.loadSavedConfig = loadSavedConfig;

  HLR.wanIf = function (c) { return primaryOf(c); };
  HLR.uplinks = function (c) { return uplinksOf(c); };
  HLR.halowBases = function (c) { return halowBases(c); };
  HLR.halowDefaultCreds = function (c) { return halowDefaultCreds(c); };
  HLR.baseWdMinMinutes = function (c) { return baseWdMinMinutes(c); };
  HLR.loraChip = function (board) { return loraChip(boardOf(board)); };
  HLR.displayItems = function () { return JSON.parse(JSON.stringify(DISPLAY_CATALOG)); };
  HLR.loraRf = function (c, board, chan) { return loraRf(canon(c, boardOf(board)), boardOf(board), chan); };
  HLR.loraRegion = function (code) { return loraRegion(code); };
  HLR.loraMaxDbm = function (r, f, bwHz) { return loraMaxDbm(r, f, bwHz); };
})();
