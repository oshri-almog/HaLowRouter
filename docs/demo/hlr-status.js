/*
 * HaLowRouter web UI demo: SIMULATION of the firmware's status output.
 *
 * Nothing here talks to a router. These functions build the JSON a HaLowRouter 1.2.0 unit
 * would return, from the demo's configuration, so the real web UI (served from GitHub Pages
 * with demo.js intercepting /api/*) behaves like a live unit:
 *
 *   HLR.status(cfg, board, rt)       GET /api/status       netStatusJson()        netmgr.cpp
 *   HLR.clients(cfg, board, rt)      GET /api/clients      clientsJson()          clients.cpp
 *   HLR.channels(region, board)      GET /api/channels     netChannelsJson()      netmgr.cpp
 *   HLR.scanHalow(cfg, board)        GET /api/scan/halow   netHalowScanJson()     netmgr.cpp
 *   HLR.scanWifi(cfg, board)         GET /api/scan/wifi    netWifiScanJson()      netmgr.cpp
 *   HLR.ping(host, cfg, board)       GET /api/ping         handlePing()           webui.cpp
 *   HLR.bootLog(cfg, board, reason, opts)  boot lines of /api/log (logf formats of setup() and netBegin());
 *                                    opts.usbPaused as rt.usbPaused
 *
 *   board: "rc32" (Heltec HaLow backend, every feature) or "xiao" (Morse backend: HaLow off/sta,
 *          regions US/CA/AU, no 2.4 GHz Wi-Fi, no Ethernet)
 *   rt:    { uptimeS, nowS, resetReason, configWarning, tick, usbPaused }  (tick = seconds since page load;
 *          usbPaused = "maintenance" for the one boot after POST /api/usb/flashmode, or "safe_mode")
 *          With sys.wan_watchdog_min set and the WAN down, the uptime is folded into the watchdog
 *          period and reset_reason becomes "software" (the unit has restarted itself).
 *
 * The simulated world (all names, MACs and addresses are samples: documentation-style or private
 * ranges, the same as firmware/tools/mock_server.py):
 *   - a home router 192.168.1.1 on the Ethernet port (DHCP gives the unit 192.168.1.57)
 *   - 2.4 GHz networks HomeWiFi (ch 6), Neighbour-5G (ch 11), CoffeeShop (ch 1, open)
 *   - HaLow networks (902-928 MHz, seen with region US or CA): "HaLowRouter" (a base unit running
 *     the factory defaults: password "halowrouter", ch 28 / 8 MHz, HaLow LAN 192.168.150.0/24;
 *     also answers as a mesh gateway with that mesh ID) and "farm-gateway" (ch 44, SAE)
 *   - remote unit "halow-router-dd60": a HaLow client of SSID "HaLowRouter" / "halowrouter" (US),
 *     sharing its clients camera, nas (Ethernet) and tablet (Wi-Fi)
 *   - LAN devices: phone and laptop on Wi-Fi, a printer on an Ethernet LAN, "usb-pc" on USB.
 *     A unit whose uplink is HaLow plays the remote role: tablet on Wi-Fi, camera and nas on
 *     Ethernet.
 * Links come up only when the configuration would really work (matching SSID / password /
 * region / channel, pins of the W5500 hat, DHCP on, ...); everything else reports "down" or
 * "not connected" exactly like the firmware does.
 *
 * Plain ES2019, no modules, no libraries.
 */
(function () {
  'use strict';
  var HLR = window.HLR = window.HLR || {};

  var FW = '1.2.0';
  var ZERO = '0.0.0.0';
  var ZERO_MAC = '00:00:00:00:00:00';

  // ------------------------------------------------------------------ boards

  var BOARDS = {
    rc32: {
      name: 'rc32', backend: 'heltec', morse: false, wifi: true, eth: true,
      halowModes: ['off', 'ap', 'sta', 'mesh_gw', 'mesh_point'], regions: null,
      hostname: 'halow-router-ddc4',
      mac: { sta: '2A:84:85:9D:DD:C4', ap: '2A:84:85:9D:DD:C5', eth: '2A:84:85:9D:DD:C7',
             halow: '7A:72:64:ED:DD:C4', usb: '2E:84:85:9D:DD:C4' },
      ram: { base: 230000, psram: 8345552 }, temp: 47.2
    },
    xiao: {
      name: 'xiao', backend: 'morse', morse: true, wifi: false, eth: false,
      halowModes: ['off', 'sta'], regions: ['US', 'CA', 'AU'],
      hostname: 'halow-xiao-5e10',
      mac: { sta: '2A:84:85:6A:5E:10', ap: '2A:84:85:6A:5E:11', eth: '2A:84:85:6A:5E:13',
             halow: '7A:72:64:5E:10:20', usb: '2E:84:85:6A:5E:10' },
      ram: { base: 214000, psram: 8351840 }, temp: 44.6
    }
  };
  function boardOf(b) { return String(b || '').toLowerCase() === 'xiao' ? 'xiao' : 'rc32'; }

  // Morse chip / library versions reported by the MM6108 (both backends)
  var MORSE = { lib: '2.10.4-esp32', fw: '1.17.6', chip: '0x0306', bcfDesc: 'mm6108-mf16858', bcfVer: '1.0' };
  // W5500 hat pinout (hardware/README.md): another CS/SCK/MOSI/MISO means no chip answers
  var HAT_PINS = { cs: 42, sck: 41, mosi: 40, miso: 38 };
  var USB_HOST_MAC = '02:00:5E:10:20:30';   // sample host-side MAC of the USB network adapter
  var USB_VIDPID = '303A:4071';

  // ------------------------------------------------------------------ the simulated world

  var HOME = { gw: '192.168.1.1', mask: '255.255.255.0', ip: '192.168.1.57', dns: '192.168.1.1' };

  var WIFI_NETS = [
    { ssid: 'HomeWiFi', bssid: 'CE:F5:74:95:F2:BB', rssi: -52, channel: 6, open: false,
      ip: '192.168.1.64', mask: '255.255.255.0', gw: '192.168.1.1', dns: '192.168.1.1' },
    { ssid: 'Neighbour-5G', bssid: 'A0:11:22:33:44:55', rssi: -80, channel: 11, open: false,
      ip: '192.168.0.37', mask: '255.255.255.0', gw: '192.168.0.1', dns: '192.168.0.1' },
    { ssid: 'CoffeeShop', bssid: 'B0:11:22:33:44:66', rssi: -86, channel: 1, open: true,
      ip: '10.12.3.181', mask: '255.255.248.0', gw: '10.12.0.1', dns: '10.12.0.1' }
  ];

  // The base unit seen by a HaLow client. An RC32 demo unit is itself "halow-router-ddc4"
  // (and owns that HaLow MAC), so its base is another unit. hasDd60: the sample remote unit
  // "halow-router-dd60" (192.168.150.100) is also a station of that base, so the base's NETWORK
  // list includes it and its devices.
  var BASES = {
    ddc4: { name: 'halow-router-ddc4', halow: '7A:72:64:ED:DD:C4', wanMac: '2A:84:85:9D:DD:C7', hasDd60: true },
    b7e2: { name: 'halow-router-b7e2', halow: '7A:72:64:ED:B7:E2', wanMac: '2A:84:85:9D:B7:E5', hasDd60: false }
  };
  var DD60_ON_BASE = '192.168.150.100';
  var BASE_LAN = { ip: '192.168.150.1', mask: '255.255.255.0', client: '192.168.150.101' };
  var BASE_DEVICES = [
    { mac: 'DA:64:0C:CC:51:6F', ip: '192.168.4.100', iface: 'wifi', host: 'phone', rssi: -41, dhcp: true, seen: 1 },
    { mac: '3C:22:FB:10:7A:02', ip: '192.168.4.101', iface: 'wifi', host: 'laptop', rssi: -63, dhcp: true, seen: 1 }
  ];
  function pickBase(bn, hostname) {
    var b = bn === 'xiao' ? BASES.ddc4 : BASES.b7e2;
    if (String(hostname).toLowerCase() === b.name) b = b === BASES.ddc4 ? BASES.b7e2 : BASES.ddc4;
    return b;
  }
  function halowNets(base) {
    return [
      { ssid: 'HaLowRouter', bssid: base.halow, rssi: -58, noise: -91, linkRssi: -61, linkNoise: -92, channel: 28,
        bw: 8, freq: 916000, sec: 'SAE', pass: 'halowrouter', regions: ['US', 'CA'], base: base, mesh: true,
        ip: BASE_LAN.client, mask: BASE_LAN.mask, gw: BASE_LAN.ip, dns: BASE_LAN.ip },
      { ssid: 'farm-gateway', bssid: '0C:BF:74:12:34:56', rssi: -84, noise: -92, linkRssi: -86, linkNoise: -93,
        channel: 44, bw: 8, freq: 924000, sec: 'SAE', pass: null, regions: ['US', 'CA'], base: null, mesh: false,
        ip: '10.42.0.57', mask: '255.255.255.0', gw: '10.42.0.1', dns: '10.42.0.1' }
    ];
  }

  // Remote unit that joins this unit's HaLow AP / mesh (client of the factory-default network)
  var REMOTE = {
    name: 'halow-router-dd60', mac: '78:72:64:ED:DD:60', ssid: 'HaLowRouter', pass: 'halowrouter',
    regions: ['US', 'CA'], meshCh: 28, meshBw: 8, rssi: -58, noise: -91,
    devices: [
      { mac: '02:1A:7D:30:44:10', ip: '192.168.120.100', iface: 'eth', host: 'camera', dhcp: true, seen: 6 },
      { mac: '02:1A:7D:30:44:11', ip: '192.168.120.20', iface: 'eth', host: '', dhcp: false, seen: 4 },   // static address: no DHCP hostname
      { mac: '5E:21:9A:0B:C3:77', ip: '192.168.105.100', iface: 'wifi', host: 'tablet', rssi: -55, dhcp: true, seen: 1 }
    ]
  };

  // Devices on this unit's LANs. join = seconds after boot when the device appeared.
  // dhcp: DHCP client (gets dhcp_start + n); static: host number inside the subnet.
  var LOCAL = {
    base: {
      eth: [{ mac: '02:1A:7D:30:44:20', host: 'printer', dhcp: true, join: 14 }],
      wifi: [{ mac: 'DA:64:0C:CC:51:6F', host: 'phone', rssi: -41, dhcp: true, join: 21 },
             { mac: '3C:22:FB:10:7A:02', host: 'laptop', rssi: -63, dhcp: true, join: 754 }]
    },
    remote: {
      eth: [{ mac: '02:1A:7D:30:44:10', host: 'camera', dhcp: true, join: 12 },
            { mac: '02:1A:7D:30:44:11', host: 'nas', dhcp: false, stat: 20, join: 12 }],
      wifi: [{ mac: '5E:21:9A:0B:C3:77', host: 'tablet', rssi: -55, dhcp: true, join: 30 }]
    },
    usb: { mac: USB_HOST_MAC, host: 'usb-pc', dhcp: true, join: 6 },
    dd60Join: 9
  };

  // ------------------------------------------------------------------ regulatory database
  // mmregdb.c of the HaLow SDK (libraries/wifi-halow/src), in regulatory_db_domains order
  // (AU = the IEEE 802.11-2024 list, MM_REGDB_DEFAULT_S1G_CHANNEL_LIST_AU).
  // Per channel: [s1g_chan_num, bw_mhz, centre_freq_hz / 1000, max_tx_eirp_dbm, duty_cycle_sta]
  var REGDB = {
    AU: [
      [28,1,916000,30,10000], [30,1,917000,30,10000], [32,1,918000,30,10000], [34,1,919000,30,10000], [36,1,920000,30,10000], [38,1,921000,30,10000], [40,1,922000,30,10000], [42,1,923000,30,10000],
      [44,1,924000,30,10000], [46,1,925000,30,10000], [48,1,926000,30,10000], [50,1,927000,30,10000], [29,2,916500,30,10000], [33,2,918500,30,10000], [37,2,920500,30,10000], [41,2,922500,30,10000],
      [45,2,924500,30,10000], [49,2,926500,30,10000], [31,4,917500,30,10000], [39,4,921500,30,10000], [47,4,925500,30,10000], [35,8,919500,30,10000], [43,8,923500,30,10000]
    ],
    CA: [
      [1,1,902500,36,10000], [3,1,903500,36,10000], [5,1,904500,36,10000], [7,1,905500,36,10000], [9,1,906500,36,10000], [11,1,907500,36,10000], [13,1,908500,36,10000], [15,1,909500,36,10000],
      [17,1,910500,36,10000], [19,1,911500,36,10000], [21,1,912500,36,10000], [23,1,913500,36,10000], [25,1,914500,36,10000], [27,1,915500,36,10000], [29,1,916500,36,10000], [31,1,917500,36,10000],
      [33,1,918500,36,10000], [35,1,919500,36,10000], [37,1,920500,36,10000], [39,1,921500,36,10000], [41,1,922500,36,10000], [43,1,923500,36,10000], [45,1,924500,36,10000], [47,1,925500,36,10000],
      [49,1,926500,36,10000], [51,1,927500,36,10000], [2,2,903000,36,10000], [6,2,905000,36,10000], [10,2,907000,36,10000], [14,2,909000,36,10000], [18,2,911000,36,10000], [22,2,913000,36,10000],
      [26,2,915000,36,10000], [30,2,917000,36,10000], [34,2,919000,36,10000], [38,2,921000,36,10000], [42,2,923000,36,10000], [46,2,925000,36,10000], [50,2,927000,36,10000], [8,4,906000,36,10000],
      [16,4,910000,36,10000], [24,4,914000,36,10000], [32,4,918000,36,10000], [40,4,922000,36,10000], [48,4,926000,36,10000], [12,8,908000,36,10000], [28,8,916000,36,10000], [44,8,924000,36,10000]
    ],
    EU: [
      [1,1,863500,16,280], [3,1,864500,16,280], [5,1,865500,16,280], [7,1,866500,16,280], [9,1,867500,16,280], [2,2,864000,16,280], [6,2,866000,16,280]
    ],
    GB: [
      [1,1,863500,16,280], [3,1,864500,16,280], [5,1,865500,16,280], [7,1,866500,16,280], [9,1,867500,16,280], [2,2,864000,16,280], [6,2,866000,16,280], [33,1,917900,16,280],
      [35,1,918900,16,280]
    ],
    IN: [
      [5,1,865500,16,280], [7,1,866500,16,280], [9,1,867500,16,280]
    ],
    JP: [
      [9,1,921000,16,1000], [13,1,923000,16,1000], [15,1,924000,16,1000], [17,1,925000,16,1000], [19,1,926000,16,1000], [21,1,927000,16,1000], [2,2,923500,16,1000], [4,2,924500,16,1000],
      [6,2,925500,16,1000], [8,2,926500,16,1000], [36,4,924500,16,1000], [38,4,925500,16,1000]
    ],
    KR: [
      [1,1,918000,4,10000], [3,1,919000,4,10000], [5,1,920000,4,10000], [7,1,921000,4,10000], [9,1,922000,10,10000], [11,1,923000,10,10000], [2,2,918500,4,10000], [6,2,920500,4,10000],
      [10,2,922500,10,10000], [8,4,921500,4,10000], [18,1,926500,17,10000], [20,1,927500,17,10000], [22,1,928500,17,10000], [24,1,929500,17,10000], [19,2,927000,20,10000], [23,2,929000,20,10000]
    ],
    NZ: [
      [27,1,915500,30,10000], [29,1,916500,30,10000], [31,1,917500,30,10000], [33,1,918500,30,10000], [35,1,919500,30,10000], [37,1,920500,36,10000], [39,1,921500,36,10000], [41,1,922500,36,10000],
      [43,1,923500,36,10000], [45,1,924500,36,10000], [47,1,925500,36,10000], [49,1,926500,36,10000], [51,1,927500,36,10000], [30,2,917000,30,10000], [34,2,919000,30,10000], [38,2,921000,36,10000],
      [42,2,923000,36,10000], [46,2,925000,36,10000], [50,2,927000,36,10000], [32,4,918000,30,10000], [40,4,922000,36,10000], [48,4,926000,36,10000], [44,8,924000,36,10000]
    ],
    US: [
      [1,1,902500,36,10000], [3,1,903500,36,10000], [5,1,904500,36,10000], [7,1,905500,36,10000], [9,1,906500,36,10000], [11,1,907500,36,10000], [13,1,908500,36,10000], [15,1,909500,36,10000],
      [17,1,910500,36,10000], [19,1,911500,36,10000], [21,1,912500,36,10000], [23,1,913500,36,10000], [25,1,914500,36,10000], [27,1,915500,36,10000], [29,1,916500,36,10000], [31,1,917500,36,10000],
      [33,1,918500,36,10000], [35,1,919500,36,10000], [37,1,920500,36,10000], [39,1,921500,36,10000], [41,1,922500,36,10000], [43,1,923500,36,10000], [45,1,924500,36,10000], [47,1,925500,36,10000],
      [49,1,926500,36,10000], [51,1,927500,36,10000], [2,2,903000,36,10000], [6,2,905000,36,10000], [10,2,907000,36,10000], [14,2,909000,36,10000], [18,2,911000,36,10000], [22,2,913000,36,10000],
      [26,2,915000,36,10000], [30,2,917000,36,10000], [34,2,919000,36,10000], [38,2,921000,36,10000], [42,2,923000,36,10000], [46,2,925000,36,10000], [50,2,927000,36,10000], [8,4,906000,36,10000],
      [16,4,910000,36,10000], [24,4,914000,36,10000], [32,4,918000,36,10000], [40,4,922000,36,10000], [48,4,926000,36,10000], [12,8,908000,36,10000], [28,8,916000,36,10000], [44,8,924000,36,10000]
    ]
  };
  var REGDB_ORDER = Object.keys(REGDB);

  // mmwlan_lookup_regulatory_domain(): first two characters, case-sensitive
  function regLookup(region) {
    var r = region == null ? 'US' : String(region);
    for (var i = 0; i < REGDB_ORDER.length; i++) {
      var cc = REGDB_ORDER[i];
      if (cc.charAt(0) === (r.charAt(0) || '\0') && cc.charAt(1) === (r.charAt(1) || '\0')) return REGDB[cc];
    }
    return null;
  }
  function regChannel(region, ch, bw) {
    var l = regLookup(region) || [];
    for (var i = 0; i < l.length; i++) if (l[i][0] === ch && (!bw || l[i][1] === bw)) return l[i];
    return null;
  }

  // ------------------------------------------------------------------ helpers

  function ipToInt(s) {
    var m = /^\s*(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\s*$/.exec(String(s == null ? '' : s));
    if (!m) return null;
    var n = 0;
    for (var i = 1; i <= 4; i++) {
      var v = Number(m[i]);
      if (v > 255) return null;
      n = n * 256 + v;
    }
    return n;
  }
  function intToIp(n) {
    n = n >>> 0;
    return [n >>> 24, (n >>> 16) & 255, (n >>> 8) & 255, n & 255].join('.');
  }
  function norm(ip) { var n = ipToInt(ip); return n == null ? ZERO : intToIp(n); }
  function nz(ip) { var n = ipToInt(ip); return n != null && n !== 0; }
  function inNet(ip, netIp, mask) {
    var a = ipToInt(ip), b = ipToInt(netIp), m = ipToInt(mask);
    if (a == null || b == null || m == null) return false;
    return ((a & m) >>> 0) === ((b & m) >>> 0);
  }
  function hostOf(lan, n) {   // network address + n, null when outside the subnet
    var ip = ipToInt(lan.ip), m = ipToInt(lan.mask);
    if (ip == null || m == null) return null;
    var size = (~m >>> 0) + 1;
    if (n <= 0 || n >= size - 1) return null;
    return intToIp(((ip & m) >>> 0) + n);
  }
  function plus(ip, k) { var n = ipToInt(ip); return n == null ? null : intToIp(n + k); }
  function lc(s) { return String(s == null ? '' : s).toLowerCase(); }
  function has(list, x) { return list.indexOf(x) >= 0; }
  function isObj(x) { return x && typeof x === 'object' && !Array.isArray(x); }
  function clone(x) { return x == null ? x : JSON.parse(JSON.stringify(x)); }
  function merge(dst, src) {
    if (!isObj(src)) return dst;
    Object.keys(src).forEach(function (k) {
      var v = src[k];
      if (v === undefined || v === null) return;
      if (isObj(v) && isObj(dst[k])) merge(dst[k], v);
      else dst[k] = clone(v);
    });
    return dst;
  }
  // smooth deterministic wobble in [-amp, amp] (RSSI, temperature, heap)
  function wob(seed, t, amp) { return Math.round(amp * Math.sin(t * 0.37 + seed * 2.1) * Math.cos(t * 0.11 + seed)); }
  function rnd(a, b) { return a + Math.floor(Math.random() * (b - a + 1)); }
  function f32(x) { return typeof Math.fround === 'function' ? Math.fround(x) : x; }   // temperatureRead() is a float

  function lanDefaults(third) {
    return { ip: '192.168.' + third + '.1', mask: '255.255.255.0', dhcp: true, dhcp_start: '192.168.' + third + '.100',
             dhcp_end: '192.168.' + third + '.199', lease_min: 120, nat: true };
  }
  // configDefaults() for the board; a stored demo config is laid over it
  function defaults(B) {
    var suffix = B.hostname.slice(-4).toUpperCase();
    var c = {
      sys: { hostname: B.hostname, admin_user: 'admin', admin_pass: 'admin', ntp: 'pool.ntp.org', tz: 'UTC0',
             remote_admin: false, dns_proxy: true, dns1: ZERO, dns2: ZERO, wan_watchdog_min: 0, mdns: true,
             share_clients: true },
      wan: { dhcp: true, ip: '192.168.1.2', mask: '255.255.255.0', gw: '192.168.1.1', dns1: '1.1.1.1', dns2: '8.8.8.8' },
      eth: { mode: 'wan', chip: 'auto', lan: lanDefaults(110),
             pins: { cs: 42, sck: 41, mosi: 40, miso: 38, rst: 39, 'int': 4 }, spi_mhz: 20 },
      wifi: { mode: 'ap', ap_ssid: 'HaLowRouter-' + suffix, ap_pass: 'halowsetup', ap_channel: 6, ap_hidden: false,
              ap_max_clients: 8, lan: lanDefaults(4), sta_ssid: '', sta_pass: '', tx_power_qdbm: 0 },
      halow: { mode: 'ap', region: 'US', ssid: 'HaLowRouter', pass: 'halowrouter', channel: 28, bw: 8, max_stas: 8,
               tx_power_dbm: 0, beacon_tu: 0, dtim: 0, lan: lanDefaults(150), mesh_peers: ['', '', '', ''] },
      usb: { mode: 'off', offer_gateway: true, lan: lanDefaults(170) },
      port_forwards: []
    };
    if (B.morse) {
      c.eth.mode = 'off';
      c.eth.pins = { cs: -1, sck: -1, mosi: -1, miso: -1, rst: -1, 'int': -1 };
      c.wifi.mode = 'off';
      c.halow.mode = 'sta';
      c.usb.mode = 'lan';
    }
    return c;
  }
  function canon(cfg, B) {
    var c = merge(defaults(B), cfg || {});
    c.halow.region = String(c.halow.region || '').toUpperCase();
    ['eth', 'wifi', 'halow', 'usb'].forEach(function (k) { c[k].mode = lc(c[k].mode); });
    if (!Array.isArray(c.port_forwards)) c.port_forwards = [];
    if (!Array.isArray(c.halow.mesh_peers)) c.halow.mesh_peers = [];
    return c;
  }

  // ------------------------------------------------------------------ the model
  // One description of the unit, used by every endpoint so they agree with each other.

  // WAN watchdog (netLoop): with sys.wan_watchdog_min set, a unit whose WAN stays down reboots
  // (ESP.restart, reset reason "software") once it has been down longer than that, so its
  // uptime never runs past one watchdog period. The WAN state does not depend on the uptime,
  // so the model is built once and, if the watchdog would have fired, rebuilt with the
  // uptime folded into the period.
  var WD_BOOT_S = 3;   // boot -> first loop() pass that notes the WAN down
  function model(cfgIn, boardIn, rtIn) {
    var rt = rtIn || {};
    var M = model0(cfgIn, boardIn, rt);
    var min = Math.floor(Number(M.c.sys.wan_watchdog_min) || 0);
    M.wdRebooted = false;
    if (min > 0 && M.wanIf !== 'none' && !M.wan.up) {
      var period = WD_BOOT_S + min * 60 + 1;   // "> min * 60000 ms" down, then restart
      if (M.up >= period) {
        var rt2 = {};
        Object.keys(rt).forEach(function (k) { rt2[k] = rt[k]; });
        rt2.uptimeS = M.up % period;
        M = model0(cfgIn, boardIn, rt2);
        M.wdRebooted = true;
      }
    }
    return M;
  }

  function model0(cfgIn, boardIn, rtIn) {
    var bn = boardOf(boardIn), B = BOARDS[bn], c = canon(cfgIn, B), rt = rtIn || {};
    var up = Math.max(0, Math.floor(Number(rt.uptimeS) || 0));
    var t = Math.floor(Number(rt.tick) || 0);
    var M = { bn: bn, B: B, c: c, rt: rt, up: up, t: t, me: c.sys.hostname };
    M.base = pickBase(bn, c.sys.hostname);
    M.hnets = halowNets(M.base);

    // configWanIf()
    M.wanIf = c.eth.mode === 'wan' ? 'eth'
      : (c.halow.mode === 'sta' || c.halow.mode === 'mesh_point') ? 'halow'
      : (c.wifi.mode === 'sta' || c.wifi.mode === 'apsta') ? 'wifi' : 'none';
    M.role = M.wanIf === 'halow' ? 'remote' : 'base';

    // ---- Ethernet (ethBegin)
    var e = { mode: c.eth.mode, on: B.eth && c.eth.mode !== 'off', present: false, chip: '' };
    if (e.on) {
      var p = c.eth.pins || {};
      e.pinsOk = p.cs === HAT_PINS.cs && p.sck === HAT_PINS.sck && p.mosi === HAT_PINS.mosi && p.miso === HAT_PINS.miso;
      e.cfgChip = lc(c.eth.chip) || 'auto';
      e.present = e.pinsOk && e.cfgChip !== 'w5100';   // the hat carries a W5500
      if (e.present) e.chip = 'w5500';
      e.mhz = Number(c.eth.spi_mhz) || 20;
    }
    M.eth = e;

    // ---- 2.4 GHz Wi-Fi (wifiBegin)
    var w = { mode: c.wifi.mode, started: B.wifi && c.wifi.mode !== 'off' };
    w.ap = w.started && (w.mode === 'ap' || w.mode === 'apsta');
    w.sta = w.started && (w.mode === 'sta' || w.mode === 'apsta');
    if (w.sta) {
      var net = null;
      WIFI_NETS.forEach(function (n) { if (n.ssid === c.wifi.sta_ssid) net = n; });
      var pass = String(c.wifi.sta_pass || '');
      w.net = net;
      w.reason = 0;
      if (!net) w.reason = 201;                                     // NO_AP_FOUND
      else if (w.mode === 'apsta' && net.channel !== Number(c.wifi.ap_channel)) w.reason = 201;   // searches the AP channel only
      else if (net.open ? pass.length > 0 : pass.length < 8) w.reason = net.open ? 201 : 15;   // security mismatch / 4-way handshake
      w.connected = !!net && !w.reason;
    }
    w.apChannel = w.connected && w.mode === 'apsta' ? w.net.channel : Number(c.wifi.ap_channel) || 6;
    M.wifi = w;

    // ---- HaLow (halowBegin)
    var h = { mode: c.halow.mode, on: c.halow.mode !== 'off', started: c.halow.mode !== 'off' };
    if (B.morse) {
      h.isSta = h.on;            // the Morse backend is a station only (validation allows off / sta)
    } else {
      h.isAp = h.mode === 'ap';
      h.isMeshGw = h.mode === 'mesh_gw';
      h.isSta = h.mode === 'sta';
      h.isMeshPt = h.mode === 'mesh_point';
    }
    h.lan = !!(h.isAp || h.isMeshGw);
    var region = c.halow.region;
    if (h.lan || h.isMeshPt) {
      h.chan = regChannel(region, Number(c.halow.channel), Number(c.halow.bw) || 0);
      if (!h.chan) h.started = false;   // HaLow.AP() / meshBegin() fail on a channel the region lacks
    }
    var peersCfg = (c.halow.mesh_peers || []).filter(function (x) { return x; }).map(function (x) { return String(x).toUpperCase(); });
    var hpass = String(c.halow.pass == null ? '' : c.halow.pass);
    if (h.started && h.isSta) {
      var hn = null;
      M.hnets.forEach(function (n) { if (n.ssid === c.halow.ssid) hn = n; });
      h.net = hn;
      h.connected = !!hn && has(hn.regions, region) && (hn.sec === 'OPEN' ? !hpass : (hn.pass ? hpass === hn.pass : hpass.length >= 8));
    } else if (h.started && h.isMeshPt) {
      var mn = M.hnets[0];
      h.net = mn;
      h.connected = c.halow.ssid === mn.ssid && has(mn.regions, region) && hpass === mn.pass &&
        Number(c.halow.channel) === mn.channel && h.chan && h.chan[1] === mn.bw &&
        (!peersCfg.length || has(peersCfg, mn.bssid));
    } else if (h.started && h.lan) {
      h.connected = true;
      // does the sample remote unit join? (it is a client / mesh point of the factory network)
      h.dd60 = lc(M.me) !== REMOTE.name && c.halow.ssid === REMOTE.ssid && hpass === REMOTE.pass && has(REMOTE.regions, region) &&
        (h.isAp ? Number(c.halow.max_stas) >= 1
                : Number(c.halow.channel) === REMOTE.meshCh && h.chan[1] === REMOTE.meshBw &&
                  (!peersCfg.length || has(peersCfg, REMOTE.mac))) && up >= LOCAL.dd60Join;
    }
    M.halow = h;

    // ---- USB network adapter
    // rt.usbPaused ("maintenance" after POST /api/usb/flashmode, or "safe_mode"): usbnetBegin()
    // returns early for this boot, so the adapter never starts and no host can attach
    var paused = rt.usbPaused === 'maintenance' || rt.usbPaused === 'safe_mode' ? rt.usbPaused : null;
    M.usb = { on: c.usb.mode === 'lan' };
    M.usb.paused = M.usb.on ? paused : null;
    M.usb.started = M.usb.on && !M.usb.paused;
    M.usb.link = M.usb.started && up >= LOCAL.usb.join;

    // ---- WAN
    var wan = { iface: M.wanIf, up: false, ip: ZERO, mask: ZERO, gw: ZERO, learned: [ZERO, ZERO], mac: ZERO_MAC, netif: false };
    var st = !c.wan.dhcp;
    if (M.wanIf === 'eth' && e.present) {
      wan.netif = true; wan.mac = B.mac.eth; wan.up = true;
      if (st) { wan.ip = norm(c.wan.ip); wan.mask = norm(c.wan.mask); wan.gw = norm(c.wan.gw); }
      else { wan.ip = HOME.ip; wan.mask = HOME.mask; wan.gw = HOME.gw; wan.learned = [HOME.dns, ZERO]; }
    } else if (M.wanIf === 'wifi' && w.started) {
      wan.netif = true; wan.mac = B.mac.sta; wan.up = !!w.connected;
      if (w.connected) {
        if (st) { wan.ip = norm(c.wan.ip); wan.mask = norm(c.wan.mask); wan.gw = norm(c.wan.gw); }
        else { wan.ip = w.net.ip; wan.mask = w.net.mask; wan.gw = w.net.gw; wan.learned = [w.net.dns, ZERO]; }
      } else if (st) { wan.mask = norm(c.wan.mask); wan.gw = norm(c.wan.gw); }
    } else if (M.wanIf === 'halow' && h.started) {
      wan.netif = true; wan.mac = B.mac.halow; wan.up = !!h.connected;
      if (st) { wan.ip = norm(c.wan.ip); wan.mask = norm(c.wan.mask); wan.gw = norm(c.wan.gw); }
      else if (h.connected) { wan.ip = h.net.ip; wan.mask = h.net.mask; wan.gw = h.net.gw; wan.learned = [h.net.dns, ZERO]; }
    }
    if (st && wan.up) wan.learned = [norm(c.wan.dns1), norm(c.wan.dns2)];
    // netUpstreamDns()
    wan.dns = [0, 1].map(function (i) {
      var over = i ? c.sys.dns2 : c.sys.dns1;
      if (nz(over)) return norm(over);
      if (M.wanIf !== 'none' && st) { var s = i ? c.wan.dns2 : c.wan.dns1; if (nz(s)) return norm(s); }
      if (nz(wan.learned[i])) return wan.learned[i];
      return i ? '8.8.8.8' : '1.1.1.1';
    });
    wan.downS = M.wanIf !== 'none' && !wan.up ? Math.max(0, up - WD_BOOT_S) : 0;
    M.wan = wan;
    // the upstream side: a HaLowRouter base (shares its network list) reachable as our gateway
    M.upBase = null;
    if (M.wanIf === 'halow' && wan.up && h.net && h.net.base &&
        inNet(wan.ip, BASE_LAN.ip, BASE_LAN.mask) && wan.gw === BASE_LAN.ip) M.upBase = h.net.base;

    // ---- LANs (lanActive order: eth, wifi, halow, usb)
    M.lans = [];
    function addLan(iface, l, active, isUp) {
      if (!active) return;
      M.lans.push({ iface: iface, l: l, up: !!isUp });
    }
    addLan('eth', c.eth.lan, c.eth.mode === 'lan', e.present);
    addLan('wifi', c.wifi.lan, c.wifi.mode === 'ap' || c.wifi.mode === 'apsta', w.ap);
    addLan('halow', c.halow.lan, c.halow.mode === 'ap' || c.halow.mode === 'mesh_gw', h.lan && h.started);
    addLan('usb', c.usb.lan, M.usb.on, M.usb.link);
    M.lan = {};
    M.lans.forEach(function (x) { M.lan[x.iface] = x; });

    // ---- devices on our LANs (the client registry)
    var devs = [];
    function place(iface, list) {
      var L = M.lan[iface];
      if (!L || !L.up) return;
      var l = L.l, n = 0;
      list.forEach(function (d) {
        if (up < d.join) return;
        var x = { mac: d.mac, iface: iface, rssi: d.rssi || 0, noise: 0, state: 0, aid: 0, join: d.join, dhcp: false,
                  ip: '', host: '', dhcpHost: d.host, router: false };
        if (d.stat) {
          x.ip = hostOf(l, d.stat) || '';
          if (!x.ip) return;
        } else if (l.dhcp) {
          var ip = plus(l.dhcp_start, n++);
          var endOk = ipToInt(ip) != null && ipToInt(ip) <= ipToInt(l.dhcp_end) && inNet(ip, l.ip, l.mask);
          if (endOk) { x.ip = ip; x.dhcp = true; x.host = d.host; }
        }
        if (iface === 'eth' && !x.ip) return;   // no association and no address: never seen
        devs.push(x);
      });
    }
    var pool = M.role === 'remote' ? LOCAL.remote : LOCAL.base;
    place('eth', pool.eth);
    var wl = pool.wifi.slice(0, Math.max(0, Number(c.wifi.ap_max_clients) || 0));
    place('wifi', wl);
    if (h.dd60) place('halow', [{ mac: REMOTE.mac, host: REMOTE.name, rssi: REMOTE.rssi, dhcp: true, join: LOCAL.dd60Join }]);
    if (M.usb.started) place('usb', [LOCAL.usb]);
    devs.forEach(function (d, i) {
      d.seed = i + 1;
      if (d.iface === 'wifi') { d.state = 1; d.rssi = d.rssi + wob(d.seed, t, 2); }
      if (d.iface === 'usb') d.state = 1;
      if (d.iface === 'halow') {
        d.rssi = d.rssi + wob(d.seed, t, 2);
        if (h.isAp) { d.state = 2; d.aid = 1; d.noise = REMOTE.noise + wob(d.seed + 7, t, 1); }
        else d.state = 2;   // mesh link stats
      }
      var renew = Math.max(60, (Number(M.lan[d.iface].l.lease_min) || 120) * 30);   // DHCP renewal at T1
      d.leaseS = d.dhcp ? (up - d.join) % renew : null;
      d.seenS = d.iface === 'eth' ? (t + i) % 5 : (t + i) % 2;
    });
    devs.sort(function (a, b) { return a.join - b.join; });
    M.devs = devs;

    // remote unit behind our HaLow LAN (reports to us when both share)
    var dd = null;
    devs.forEach(function (d) { if (d.mac === REMOTE.mac) dd = d; });
    M.remote = dd && dd.ip ? { dev: dd, ip: dd.ip, gw: c.halow.lan.ip } : null;
    M.share = c.sys.share_clients !== false;
    return M;
  }

  // ------------------------------------------------------------------ /api/status

  function caps(B) {
    return { halow_modes: B.halowModes.slice(), regions: B.regions ? B.regions.slice() : null, wifi: B.wifi,
             eth: B.eth, halow_scan: true };
  }

  function memObj(M, heap) {
    var t = M.t, h = M.halow;
    var o = {
      int_free: heap.free - 412 + wob(11, t, 300),
      int_min: heap.min,
      int_largest: Math.floor(Math.min(heap.free * 0.52, 110592) / 4) * 4,
      halow_guard_active: !!(h.started && (h.connected || (h.lan && M.devs.some(function (d) { return d.iface === 'halow'; })))),
      halow_tx_dropped_lowmem: 0,
      halow_rx_dropped_lowmem: 0,
      halow_tx_wait_timeouts: 0,
      halow_tx_wait_max_ms: h.started ? 14 : 0,
      halow_tx_wait_total_ms: h.started ? 180 + Math.floor(M.up / 40) : 0
    };
    if (h.on) {   // memguardHalowUp(): the chip booted, its UMAC counters can be read
      o.umac_rxq_hwm = h.started ? 6 : 0;
      o.umac_txq_hwm = h.started ? 11 : 0;
      o.umac_rxq_dropped = 0;
      o.umac_txq_dropped = 0;
      o.driver_rx_alloc_failures = 0;
    }
    return o;
  }

  HLR.status = function (cfg, board, rt) {
    var M = model(cfg, board, rt), B = M.B, c = M.c, t = M.t, rtx = M.rt;
    var w = M.wifi, h = M.halow, e = M.eth, wan = M.wan;

    // heap: every running interface holds internal RAM
    var used = (h.on ? 55000 : 0) + (w.started ? 40000 : 0) + (e.present ? 8000 : 0) + (M.usb.started ? 12000 : 0) +
               M.devs.length * 600;
    var heap = { free: B.ram.base - used + wob(3, t, 1500) };
    heap.min = Math.max(20000, B.ram.base - used - 60000 + 1200);
    var nowS = Math.floor(Number(rtx.nowS) || 0);

    var sys = {
      fw: FW,
      hostname: c.sys.hostname,
      uptime: M.up,
      heap_free: heap.free,
      heap_min: heap.min,
      psram_free: B.ram.psram - M.devs.length * 2048 - (M.remote && M.share ? 8192 : 0),
      cpu_mhz: 240,
      reset_reason: M.wdRebooted ? 'software' : (rtx.resetReason || 'power-on')   // WAN watchdog restart
    };
    if (rtx.configWarning) sys.config_warning = String(rtx.configWarning);
    sys.temp_c = f32(B.temp + wob(5, t, 4) / 10);
    // NTP starts once the WAN is up (timeAndMdnsLoop)
    sys.time = wan.up && c.sys.ntp && nowS > 1700000000 ? nowS : 0;
    sys.board = B.name;
    sys.halow_backend = B.backend;
    sys.image_tag = 'HLRBOARD=' + B.name + ';HLRHALOW=' + B.backend + ';';
    sys.caps = caps(B);

    var out = { sys: sys, mem: memObj(M, heap) };

    out.wan = { iface: wan.iface, up: wan.up, proto: c.wan.dhcp ? 'dhcp' : 'static', ip: wan.ip, mask: wan.mask,
                gw: wan.gw, dns1: wan.dns[0], dns2: wan.dns[1], down_s: wan.downS };

    // Ethernet
    var eo = { mode: c.eth.mode, present: e.present, chip: e.present ? e.chip : '', link_detect: true, link: e.present };
    if (e.present) {
      eo.speed = 100;
      eo.full_duplex = true;
      eo.mac = B.mac.eth;
      eo.ip = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : wan.ip;
    }
    out.eth = eo;

    // Wi-Fi
    var wo = { mode: c.wifi.mode, radio_init: w.started };
    if (w.started) {
      if (w.ap) {
        wo.ap_ssid = c.wifi.ap_ssid;
        wo.ap_mac = B.mac.ap;
        wo.ap_ip = norm(c.wifi.lan.ip);
        wo.ap_channel = w.apChannel;
        wo.clients = M.devs.filter(function (d) { return d.iface === 'wifi'; }).map(function (d) {
          var x = { mac: d.mac, rssi: d.rssi };
          if (d.host) x.host = d.host;
          return x;
        });
      }
      if (w.sta) {
        wo.sta_ssid = c.wifi.sta_ssid;
        wo.sta_connected = !!w.connected;
        if (w.connected) {
          wo.sta_rssi = w.net.rssi + wob(21, t, 3);
          wo.sta_bssid = w.net.bssid;
          wo.sta_channel = w.net.channel;
          wo.sta_ip = wan.ip;
        }
      }
    }
    out.wifi = wo;

    // HaLow
    var ho = { mode: c.halow.mode, started: !!h.started };
    if (B.morse && h.on) {
      ho.backend_state = 'running';
      ho.power_save = 'off';
    }
    if (h.started) {
      ho.connected = !!h.connected;
      if (M.wanIf === 'halow') ho.link_check_fails = 0;
      ho.mac = B.mac.halow;
      ho.ip = h.lan ? norm(c.halow.lan.ip) : (h.connected || !c.wan.dhcp ? wan.ip : ZERO);
      ho.region = c.halow.region;
      ho.morselib = MORSE.lib;
      ho.morse_fw = MORSE.fw;
      if (B.morse) {
        ho.chip = MORSE.chip;
        ho.bcf = MORSE.bcfDesc + ' ' + MORSE.bcfVer;
        ho.ssid = c.halow.ssid;
        if (h.connected) {
          ho.bssid = h.net.bssid;
          ho.rssi = h.net.linkRssi + wob(31, t, 2);
          ho.noise = h.net.linkNoise + wob(32, t, 1);
          ho.bw = h.net.bw;
          ho.freq_khz = h.net.freq;
        }
      } else if (h.isAp) {
        ho.ssid = c.halow.ssid;
        ho.bssid = B.mac.halow;
        ho.channel = h.chan[0];
        ho.bw = h.chan[1];
        ho.freq_khz = h.chan[2];
        ho.clients = M.devs.filter(function (d) { return d.iface === 'halow'; }).map(function (d) {
          var x = { mac: d.mac, aid: d.aid, state: 'authorized', rssi: d.rssi, noise: d.noise, bw: h.chan[1],
                    last_seen_ms: 20 + ((t * 137 + d.seed * 61) % 480) };
          if (d.host) x.host = d.host;
          return x;
        });
      } else if (h.isSta) {
        ho.ssid = c.halow.ssid;
        if (h.connected) {
          ho.bssid = h.net.bssid;
          ho.rssi = h.net.linkRssi + wob(31, t, 2);
          ho.noise = h.net.linkNoise + wob(32, t, 1);
          ho.bw = h.net.bw;
          ho.freq_khz = h.net.freq;
        }
      } else {   // mesh
        ho.ssid = c.halow.ssid;
        var peers = [];
        if (h.isMeshGw) {
          M.devs.filter(function (d) { return d.iface === 'halow'; }).forEach(function (d) {
            var p = { mac: d.mac, rssi: d.rssi, rx_bytes: 1843200 + M.up * 410 + t * 37, tx_ok: 9100 + M.up * 3, tx_fail: 12 + Math.floor(M.up / 900) };
            if (d.host) p.host = d.host;
            peers.push(p);
          });
        } else if (h.connected) {
          peers.push({ mac: h.net.bssid, rssi: -60 + wob(33, t, 2), rx_bytes: 2210400 + M.up * 520 + t * 41,
                       tx_ok: 8400 + M.up * 3, tx_fail: 9 + Math.floor(M.up / 1200) });
        }
        ho.peers = peers;
      }
    }
    out.halow = ho;

    // USB network adapter (usbnetGetStatus)
    var uo = { mode: M.usb.on ? 'lan' : 'off', started: M.usb.started, mounted: M.usb.started, suspended: false, link: M.usb.link };
    if (M.usb.on) {
      if (!M.usb.paused) {   // the MACs are picked when USB networking starts
        uo.mac = B.mac.usb;
        uo.host_mac = USB_HOST_MAC;
      }
      uo.ip = norm(c.usb.lan.ip);
      uo.offer_gateway = c.usb.offer_gateway !== false;
      if (M.usb.paused) uo.paused = M.usb.paused;
    }
    var us = M.usb.link ? Math.max(0, M.up - LOCAL.usb.join) : 0;
    uo.rx_frames = M.usb.link ? 1200 + us + t : 0;
    uo.tx_frames = M.usb.link ? 1500 + 2 * us + 2 * t : 0;
    uo.rx_drops = 0;
    uo.tx_drops = M.usb.link ? 3 : 0;
    uo.stall_resets = 0;
    out.usb = uo;

    // LANs
    out.lans = M.lans.map(function (x) {
      return { iface: x.iface, up: x.up, ip: norm(x.l.ip), mask: norm(x.l.mask), dhcp: !!x.l.dhcp, nat: !!x.l.nat,
               nat_active: !!(x.up && x.l.nat) };
    });

    // Port forwards (portFwdStatusJson, same order as the rules)
    out.port_forwards = c.port_forwards.map(function (r, i) {
      var on = !!(r && r.enabled);
      var o = { listening: on, sessions: 0, conns: 0, pkts_in: 0, pkts_out: 0, pkts_back: 0, errors: 0 };
      var dst = r && norm(r.ip);
      var target = M.devs.some(function (d) { return d.ip && d.ip === dst; });
      if (on && target && wan.up) {
        var k = i + 1, u = Math.floor(M.up / 60);
        o.conns = 3 + (k * 13) % 40 + Math.floor(u / 4) + Math.floor(t / 45);
        o.sessions = (Math.floor(t / 20) + i) % 3 === 0 ? 1 : 0;
        o.pkts_in = o.conns * 88 + u * 3 + t * 2;
        o.pkts_out = o.pkts_in - (k % 2 ? 0 : 3);
        o.pkts_back = Math.floor(o.pkts_in * (k % 2 ? 1.4 : 21.5));
      }
      return o;
    });

    // Leases (in the order they were first handed out)
    out.leases = M.devs.filter(function (d) { return d.dhcp; }).map(function (d) {
      var x = { iface: d.iface, mac: d.mac, ip: d.ip, age_s: d.leaseS };
      if (d.host) x.host = d.host;
      return x;
    });
    return out;
  };

  // ------------------------------------------------------------------ /api/clients

  function devJson(o) {
    return { mac: o.mac, ip: o.ip || '', iface: o.iface, host: o.host || '', rssi: o.rssi ? o.rssi : null,
             noise: o.noise ? o.noise : null, state: o.state === 2 ? 'authorized' : o.state === 1 ? 'associated' : null,
             aid: o.aid ? o.aid : null, unit: o.unit, kind: o.kind || 'client', dhcp: !!o.dhcp, active: true,
             last_seen_s: o.seen || 0, lease_s: o.lease == null ? null : o.lease, local: !!o.local };
  }

  HLR.clients = function (cfg, board, rt) {
    var M = model(cfg, board, rt), t = M.t, me = M.me, wan = M.wan;
    var units = [], devices = [];
    var upFresh = M.share && !!M.upBase && lc(M.upBase.name) !== lc(me);
    // no WAN netif: netWanMac() fails, the MAC is zeroed and macStr() prints ""
    units.push({ name: me, ip: wan.up ? wan.ip : '', mac: wan.netif ? wan.mac : '',
                 parent: upFresh ? M.upBase.name : '', gw: wan.up ? wan.gw : '', fw: FW, self: true, age_s: 0 });

    M.devs.forEach(function (d) {
      devices.push({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi, noise: d.noise, state: d.state,
                     aid: d.aid, unit: me, dhcp: d.dhcp, seen: d.seenS, lease: d.leaseS, local: true });
    });

    // downstream: the remote unit's REPORT (it shares too; it needs an address on our HaLow LAN)
    if (M.share && M.remote && lc(me) !== REMOTE.name) {
      var age = 2 + (t % 9);
      units.push({ name: REMOTE.name, ip: M.remote.ip, mac: REMOTE.mac, parent: me, gw: norm(M.remote.gw), fw: FW,
                   self: false, age_s: age });
      REMOTE.devices.forEach(function (d) {
        devices.push({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi ? d.rssi + wob(41, t, 2) : 0,
                       unit: REMOTE.name, dhcp: d.dhcp, seen: d.seen + age, lease: null, local: false });
      });
    }

    // upstream: the base's NETWORK list = its whole merged view minus what this unit reported
    // (sendMerged skip): the base, its own devices, its HaLow stations (this unit and, on the
    // ddc4 base, the sample remote unit dd60) and dd60's subtree
    if (upFresh) {
      var b = M.upBase, bage = 1 + (t % 7);
      var dd60 = b.hasDd60 && lc(me) !== REMOTE.name, dage = bage + 2 + (t % 9);
      units.push({ name: b.name, ip: HOME.ip, mac: b.wanMac, parent: '', gw: HOME.gw, fw: FW, self: false, age_s: bage });
      if (dd60) {
        units.push({ name: REMOTE.name, ip: DD60_ON_BASE, mac: REMOTE.mac, parent: b.name, gw: BASE_LAN.ip, fw: FW,
                     self: false, age_s: dage });
        devices.push({ mac: REMOTE.mac, ip: DD60_ON_BASE, iface: 'halow', host: REMOTE.name, rssi: REMOTE.rssi + wob(53, t, 2),
                       unit: b.name, dhcp: true, seen: 1 + bage, lease: null, local: false });
      }
      BASE_DEVICES.forEach(function (d) {
        devices.push({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi + wob(51, t, 2), unit: b.name,
                       dhcp: d.dhcp, seen: d.seen + bage, lease: null, local: false });
      });
      devices.push({ mac: M.B.mac.halow, ip: wan.ip, iface: 'halow', host: me, rssi: -58 + wob(52, t, 2), unit: b.name,
                     dhcp: !!M.c.wan.dhcp, seen: 1 + bage, lease: null, local: false });
      if (dd60) {
        REMOTE.devices.forEach(function (d) {
          devices.push({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi ? d.rssi + wob(41, t, 2) : 0,
                         unit: REMOTE.name, dhcp: d.dhcp, seen: d.seen + dage, lease: null, local: false });
        });
      }
    }

    // A unit's WAN MAC listed as a station / client of another unit: that device is the router
    devices.forEach(function (d) {
      units.forEach(function (u) {
        if (u.name !== d.unit && u.mac && u.mac !== ZERO_MAC && u.mac === d.mac) { d.kind = 'router'; d.host = u.name; }
      });
    });
    return { self: me, share: M.share, units: units, devices: devices.map(devJson) };
  };

  // ------------------------------------------------------------------ /api/channels

  HLR.channels = function (region, board) {
    var l = regLookup(region);
    var out = { channels: [] };
    if (l) out.channels = l.map(function (x) { return { ch: x[0], bw: x[1], freq_khz: x[2], eirp: x[3], duty: x[4] }; });
    else out.error = 'unknown region';
    return out;
  };

  // ------------------------------------------------------------------ scans

  HLR.scanHalow = function (cfg, board) {
    var M = model(cfg, board, { uptimeS: 3600 }), h = M.halow;
    if (!h.started) return { error: 'HaLow is not running' };
    if (!M.B.morse && (h.isAp || h.isMeshGw)) {
      // the MM6108 does not scan while it is running an AP / mesh gateway
      return { results: [], error: 'HaLow scanning works in client (STA) or mesh-point mode only' };
    }
    var res = M.hnets.filter(function (n) { return has(n.regions, M.c.halow.region); }).map(function (n) {
      var o = { ssid: n.ssid, bssid: n.bssid, rssi: n.rssi + rnd(-2, 2), noise: n.noise + rnd(-1, 1), channel: n.channel };
      if (M.B.morse) { o.bw = n.bw; o.freq_khz = n.freq; }
      o.security = n.sec;
      return o;
    });
    return { results: res };
  };

  HLR.scanWifi = function (cfg, board) {
    var M = model(cfg, board, { uptimeS: 3600 });
    if (M.c.wifi.mode === 'off') return { error: 'Wi-Fi is off' };
    if (!M.B.wifi) return { results: [], error: 'scan failed' };   // driver never initialised on the XIAO
    return { results: WIFI_NETS.map(function (n) {
      return { ssid: n.ssid, bssid: n.bssid, rssi: n.rssi + rnd(-3, 3), channel: n.channel, open: n.open };
    }) };
  };

  // ------------------------------------------------------------------ ping

  var KNOWN_NAMES = {
    'google.com': '142.250.75.14', 'www.google.com': '142.250.75.14', 'dns.google': '8.8.8.8',
    'one.one.one.one': '1.1.1.1', 'cloudflare.com': '104.16.132.229', 'pool.ntp.org': '162.159.200.123',
    'github.com': '140.82.121.4', 'example.com': '93.184.215.14'
  };
  function isPrivate(n) {
    var a = n >>> 24, b = (n >>> 16) & 255;
    return a === 0 || a === 10 || a === 127 || a >= 224 || (a === 100 && b >= 64 && b < 128) ||
      (a === 169 && b === 254) || (a === 172 && b >= 16 && b < 32) || (a === 192 && b === 168);
  }

  HLR.ping = function (host, cfg, board, count) {
    var M = model(cfg, board, { uptimeS: 3600 }), wan = M.wan;
    host = String(host == null ? '' : host);
    var n = Number(count) || 0;
    n = n <= 0 ? 4 : Math.min(n, 10);
    var ip = ipToInt(host) != null ? norm(host) : null;
    if (ip == null) {
      // Network.hostByName(): the router's own resolver asks the upstream DNS through the WAN
      var name = host.trim().toLowerCase().replace(/\.$/, '');
      if (wan.up && /^[a-z0-9-]+(\.[a-z0-9-]+)*\.[a-z]{2,}$/.test(name) && !/\.(lan|local|invalid|test|example|localhost)$/.test(name)) {   // RFC 6761 names never resolve
        if (KNOWN_NAMES[name]) ip = KNOWN_NAMES[name];
        else {
          var hsh = 0;
          for (var i = 0; i < name.length; i++) hsh = (hsh * 31 + name.charCodeAt(i)) >>> 0;
          ip = '203.0.113.' + (10 + hsh % 240);
        }
      } else if (wan.up && M.upBase && !nz(M.c.sys.dns1) && /^[a-z0-9-]+(\.lan)?$/.test(name)) {
        // upstream DNS is the base's DNS proxy: it answers names of its own devices and units
        // (rebuildDns: itself, its ancestors' devices and its direct child units, not their devices)
        var short = name.replace(/\.lan$/, '');
        if (short === M.upBase.name) ip = BASE_LAN.ip;
        if (M.share && short === lc(M.me)) ip = wan.ip;
        if (M.upBase.hasDd60 && lc(M.me) !== REMOTE.name && short === REMOTE.name) ip = DD60_ON_BASE;
        BASE_DEVICES.forEach(function (d) { if (d.host === short) ip = d.ip; });
      }
      if (ip == null) return { ok: false, error: 'cannot resolve ' + host };
    }

    // Who answers, and how fast (ms)
    var lat = null, ipn = ipToInt(ip);
    var own = [wan.up || nz(wan.ip) ? wan.ip : null].concat(M.lans.filter(function (x) { return x.up; }).map(function (x) { return norm(x.l.ip); }));
    var wanLat = { eth: [1, 3], wifi: [3, 9], halow: [11, 24], none: [1, 3] }[wan.iface];
    var netLat = { eth: [18, 31], wifi: [24, 48], halow: [42, 85], none: [18, 31] }[wan.iface];
    if (ipn !== 0 && own.indexOf(ip) >= 0) lat = [0, 1];
    if (!lat) {
      M.devs.forEach(function (d) {
        if (d.ip !== ip || !M.lan[d.iface] || !M.lan[d.iface].up) return;
        lat = { eth: [1, 2], usb: [1, 2], wifi: [3, 28], halow: [14, 40] }[d.iface];
      });
    }
    if (!lat && wan.up) {
      if (ip === wan.gw) lat = wanLat;
      else if (M.upBase && (has(['192.168.4.1', HOME.ip, HOME.gw], ip) ||
               BASE_DEVICES.some(function (d) { return d.ip === ip; }))) lat = [wanLat[0] + 2, wanLat[1] + 26];
      else if (M.upBase && M.upBase.hasDd60 && ip === DD60_ON_BASE) lat = [wanLat[0] * 2, wanLat[1] * 2];   // via the base's AP
      else if (!isPrivate(ipn)) lat = netLat;
    }
    var recv = lat ? n : 0, mn = 0, mx = 0, sum = 0;
    if (lat) {
      mn = Infinity;
      for (var k = 0; k < n; k++) {
        var v = rnd(lat[0], lat[1]);
        sum += v;
        if (v < mn) mn = v;
        if (v > mx) mx = v;
      }
    }
    return { ok: true, ip: ip, sent: n, recv: recv, min: recv ? mn : 0, avg: recv ? Math.floor(sum / recv) : 0, max: recv ? mx : 0 };
  };

  // ------------------------------------------------------------------ boot log

  var RESET_CODES = { 'power-on': 1, 'reset pin': 2, software: 3, panic: 4, watchdog: 6, 'deep-sleep': 8, brownout: 9,
                      'usb (flash / USB reset)': 11, other: 0 };

  HLR.bootLog = function (cfg, board, resetReason, opts) {
    var o = opts || {};
    var M = model(cfg, board, { uptimeS: 86400, tick: 0, usbPaused: o.usbPaused }), B = M.B, c = M.c;
    var w = M.wifi, h = M.halow, e = M.eth, wan = M.wan;
    var L = [];
    function log(s) { L.push(s); }
    function natLine(iface) {
      var x = M.lan[iface];
      if (x && x.up && x.l.nat) log('nat: NAPT enabled on ' + iface + ' LAN (' + norm(x.l.ip) + ')');
    }
    var code = typeof resetReason === 'number' ? resetReason
      : Object.prototype.hasOwnProperty.call(RESET_CODES, resetReason || 'power-on') ? RESET_CODES[resetReason || 'power-on'] : 0;
    var pins = c.eth.pins || {};
    var pinStr = 'pins CS=' + pins.cs + ' SCK=' + pins.sck + ' MOSI=' + pins.mosi + ' MISO=' + pins.miso + ' RST=' + pins.rst +
                 ' INT=' + pins['int'];

    // setup()
    log('HaLowRouter ' + FW + ' booting (reset: ' + code + ') HLRBOARD=' + B.name + ';HLRHALOW=' + B.backend + ';');
    var saved = JSON.stringify(c).length;
    log('config: loaded (' + saved + ' bytes)');
    var remembered = M.devs.filter(function (d) { return d.dhcp; }).length;
    if (remembered) log('dhcp: ' + remembered + ' remembered address' + (remembered === 1 ? '' : 'es'));

    // netBegin()
    log('net: WAN=' + M.wanIf + ' eth=' + c.eth.mode + ' wifi=' + c.wifi.mode + ' halow=' + c.halow.mode + ' usb=' + (M.usb.on ? 'lan' : 'off'));
    var dhcpWord = c.wan.dhcp ? 'DHCP' : 'static';
    var txp = Number(c.halow.tx_power_dbm) || 0;
    if (B.morse) {
      log('rng: SAR-ADC entropy source on (' + (!B.wifi || c.wifi.mode === 'off' ? '2.4 GHz radio off' : 'until Wi-Fi starts') + ')');
      if (h.on) {
        log('halow: morse ' + MORSE.lib + ' fw ' + MORSE.fw + ' chip ' + MORSE.chip + ", BCF '" + MORSE.bcfDesc + "' " + MORSE.bcfVer + ', power save off');
        if (txp) log('halow: max TX power ' + txp + ' dBm (ok)');
        log("halow: STA '" + c.halow.ssid + "' region " + c.halow.region + ' (' + dhcpWord + '), Morse backend running');
      }
    } else if (h.on) {
      if (txp) log('halow: max TX power ' + txp + ' dBm (ok)');
      var ok = h.started ? 'ok' : 'FAILED';
      if (h.mode === 'ap') {
        log("halow: AP '" + c.halow.ssid + "' region " + c.halow.region + ' ch ' + c.halow.channel + ' bw ' + c.halow.bw + ' MHz -> ' + ok);
      } else if (h.mode === 'sta') {
        log("halow: STA connecting to '" + c.halow.ssid + "' region " + c.halow.region + ' (' + dhcpWord + ')');
      } else {
        var wl = (c.halow.mesh_peers || []).filter(function (x) { return /^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$/.test(String(x)); }).length;
        log('halow: mesh ' + (h.mode === 'mesh_gw' ? 'gateway' : 'point') + " '" + c.halow.ssid + "' ch " + c.halow.channel + ' bw ' +
            c.halow.bw + ' MHz whitelist ' + wl + ' -> ' + ok);
      }
    }
    // Wi-Fi start events re-run the routing pass: the HaLow LAN is up first
    if (w.ap) natLine('halow');
    if (B.wifi) {
      if (w.ap) {
        natLine('wifi');
        var wl2 = c.wifi.lan;
        if (wl2.dhcp) log('wifi: AP DHCP server ' + norm(wl2.dhcp_start) + ' - ' + norm(wl2.dhcp_end) + ' (ok)');
        log("wifi: AP '" + c.wifi.ap_ssid + "' ch " + c.wifi.ap_channel + ', ' + norm(wl2.ip) + '/' + norm(wl2.mask));
      }
      if (w.sta) log("wifi: connecting to '" + c.wifi.sta_ssid + "' (" + dhcpWord + ')');
    } else {
      log('wifi: 2.4 GHz radio off (XIAO build)');
    }
    if (e.on) {
      if (e.cfgChip !== 'w5100') {
        log('eth: W5500 probe VERSIONR=' + (e.pinsOk ? '0x04 (ok)' : '0x00 (no response)'));
      }
      if (!e.present && e.cfgChip !== 'w5500') log('eth: W5100 probe no response');
      if (!e.present) {
        var drv = e.cfgChip === 'w5100' ? 'W5100' : 'W5500';
        log('eth: no Ethernet chip answered on SPI (check wiring / power, ' + pinStr + ')');
        if (drv === 'W5100') log('eth: W5100 init failed (RTR=0x0000, expected 0x07D0)');
        log('eth: ' + drv + ' init FAILED (check wiring / power, ' + pinStr + ')');
      } else {
        log('eth: W5500 driver started, SPI ' + e.mhz + ' MHz');
        if (c.eth.mode === 'lan') log('eth: LAN ' + norm(c.eth.lan.ip) + '/' + norm(c.eth.lan.mask));
        else if (!c.wan.dhcp) log('eth: WAN static ' + norm(c.wan.ip) + ' gw ' + norm(c.wan.gw));
        else log('eth: WAN DHCP client');
      }
    }
    if (M.usb.paused === 'maintenance') {
      log('usb: maintenance boot: USB networking paused until the next reset; console and flashing on USB-Serial/JTAG');
    } else if (M.usb.paused) {
      log('usb: the last 3 reset(s) were crashes');
      log('usb: safe mode: 3 crashes in a row, USB networking paused until the next reset; console on USB-Serial/JTAG');
    } else if (M.usb.on) {
      log('usb: note: host MAC ' + USB_HOST_MAC + ' is locally administered');
      log('usb: LAN ' + norm(c.usb.lan.ip) + '/' + norm(c.usb.lan.mask) + ', router MAC ' + B.mac.usb + ', host MAC ' + USB_HOST_MAC);
      log('usb: switching the USB port to OTG; console continues on the new USB serial port');
      log('usb: OTG device started (' + USB_VIDPID + '), console moved to the new USB serial port');
    }
    if (!w.ap) natLine('halow');

    // dnsProxyBegin(), portFwdBegin(), clientsBegin(), webBegin()
    if (c.sys.dns_proxy !== false) log('dns: proxy listening on LAN addresses, port 53');
    c.port_forwards.forEach(function (r) {
      if (!r || !r.enabled) return;
      log('fw: ' + (lc(r.proto) === 'udp' ? 'udp' : 'tcp') + ' :' + r.ext_port + ' -> ' + norm(r.ip) + ':' + r.port + ' listening');
    });
    if (M.share) log('clients: sharing the client list on udp/5356');
    log('web: admin UI on port 80');

    // loop(): links come up
    if (B.morse && h.on) {
      log('halow: STA_CONNECTING');
      if (h.connected) { log('halow: STA_CONNECTED'); log('halow: GOT_IP'); }
    } else if (h.started && h.isSta && h.connected) {
      log('halow: STA_CONNECTED');
      log('halow: GOT_IP');
    } else if (h.started && h.isMeshPt) {
      log('halow: MESH_START');
      if (h.connected) log('halow: MESH_PEER_CONNECTED');
    } else if (h.started && h.isMeshGw) {
      log('halow: MESH_START');
      if (h.dd60) log('halow: MESH_PEER_CONNECTED');
    }
    if (M.usb.link) {
      log('usb: host connected, link up');
      var ul = c.usb.lan;
      if (ul.dhcp) log('usb: DHCP server ' + norm(ul.dhcp_start) + ' - ' + norm(ul.dhcp_end) + (c.usb.offer_gateway === false ? ' (no gateway offered)' : ''));
      natLine('usb');
    }
    if (e.present) {
      log('eth: link up 100 Mbps full');
      var gotIp = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : wan.ip;
      var gotGw = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : wan.gw;
      log('eth: got IP ' + gotIp + ' gw ' + gotGw);
      if (c.eth.mode === 'lan') {
        if (c.eth.lan.dhcp) log('eth: DHCP server ' + norm(c.eth.lan.dhcp_start) + ' - ' + norm(c.eth.lan.dhcp_end));
        natLine('eth');
      }
    }
    if (w.sta) {
      if (w.connected) {
        log("wifi: connected to '" + c.wifi.sta_ssid + "'");
        log('wifi: got IP ' + wan.ip + ' gw ' + wan.gw);
      } else {
        log('wifi: disconnected (reason ' + w.reason + '), retrying with backoff');
      }
    }
    if (wan.up) {
      log('wan: up (' + wan.ip + ')');
      if (c.sys.ntp) log('ntp: syncing with ' + c.sys.ntp);
    }
    if (!B.morse && h.started && h.lan && c.halow.lan.dhcp) {
      log('halow: DHCP server ' + norm(c.halow.lan.dhcp_start) + ' - ' + norm(c.halow.lan.dhcp_end));
    }
    if (c.sys.dns_proxy === false && wan.up) {
      var before = nz(c.sys.dns1) ? norm(c.sys.dns1) : (!c.wan.dhcp && nz(c.wan.dns1) ? norm(c.wan.dns1) : '1.1.1.1');
      if (!w.ap || wan.dns[0] !== before) log('dns: LAN clients now get ' + wan.dns[0]);
    }
    if (c.sys.mdns !== false) log('mdns: http://' + c.sys.hostname + '.local/');
    return L;
  };

  // for tests / other demo files
  HLR._statusModel = model;
})();
