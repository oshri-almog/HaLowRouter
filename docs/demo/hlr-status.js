/*
 * HaLowRouter web UI demo: SIMULATION of the firmware's status output.
 *
 * Nothing here talks to a router. These functions build the JSON a HaLowRouter 1.11.0 unit
 * would return, from the demo's configuration, so the real web UI (served from GitHub Pages
 * with demo.js intercepting /api/*) behaves like a live unit:
 *
 *   HLR.status(cfg, board, rt)       GET /api/status       netStatusJson()        netmgr.cpp
 *   HLR.clients(cfg, board, rt)      GET /api/clients      clientsJson()          clients.cpp
 *   HLR.channels(region, board)      GET /api/channels     netChannelsJson()      netmgr.cpp
 *   HLR.scanHalow(cfg, board)        GET /api/scan/halow   netHalowScanJson()     netmgr.cpp
 *   HLR.scanHalowAsync(cfg, board, rt, scan, start, nowMs)  GET /api/scan/halow?async=1[&start=1]
 *                                    netHalowScanAsyncJson()  netmgr.cpp
 *   HLR.scanWifi(cfg, board)         GET /api/scan/wifi    netWifiScanJson()      netmgr.cpp
 *   HLR.ping(host, cfg, board, count, rt)  GET /api/ping   handlePing()           webui.cpp
 *   HLR.uplinkUse(cfg, board, rt, iface)   POST /api/uplink/use  uplinksUse()    webui.cpp, uplinks.cpp
 *   HLR.halowSwitch(cfg, board, rt, to)    POST /api/halow/switch  baseSelSwitch()  webui.cpp, basesel.cpp
 *   HLR.meshUse(cfg, board, rt, gw)        POST /api/mesh/use  meshgwUse()          webui.cpp, meshgw.cpp
 *   HLR.bootLog(cfg, board, reason, opts)  boot lines of /api/log (logf formats of setup() and netBegin());
 *                                    opts.usbPaused as rt.usbPaused
 *   HLR.loraModel(cfg, board)        the LoRa radio's state (ready / off / the XIAO's MISO error) and settings;
 *                                    status.lora (loraStatusJson, lora.cpp) and caps.lora / lora_chip come with HLR.status;
 *                                    rt.lora = what demo.js's pings, commands and adverts added since boot
 *                                    status.gps (gps.cpp): the demo world's receiver at a made-up spot
 *
 *   board: "rc32" (Heltec HaLow backend, every feature, up to 4 uplinks) or "xiao" (Morse backend:
 *          HaLow off/sta, regions US/CA/AU, no 2.4 GHz Wi-Fi, no Ethernet, one uplink, no USB uplink)
 *   rt:    { uptimeS, nowS, resetReason, configWarning, tick, usbPaused,
 *            pin, hold, holdUntilS, switches, lastSwitch, lastRestart,
 *            basePin, baseManual, baseMoveAt, baseBl, baseMoves, lastBaseMove,
 *            meshPin, meshSwitches, meshLast }
 *          tick = seconds since page load; usbPaused = "maintenance" for the one boot after POST
 *          /api/usb/flashmode, or "safe_mode". The rest is the RAM state of the running unit that
 *          demo.js keeps, from HLR.uplinkUse() and reboots: the uplink chosen with "Use now", the
 *          uplink the engine stays on until uptime holdUntilS (null = until a restart) after "auto",
 *          the switches made since boot and the last one ({from, to, reason, at_s}), and the
 *          restart record ({cause, uptimeS}, sys.last_restart). The base* keys are the BASE
 *          selector's, from HLR.halowSwitch(): the BASE chosen by hand and when that move began,
 *          blacklisted BSSIDs ({bssid: {until, why}}, uptimes), moves made by hand, the last move.
 *          The mesh* keys are a mesh point's, from HLR.meshUse(): the gateway chosen with Use (0 =
 *          automatic), the switches since the first selection and the last one.
 *          With sys.wan_watchdog_min set and no uplink up, the uptime is folded into the watchdog
 *          period and reset_reason becomes "software" (the unit has restarted itself).
 *
 * The simulated world (all names, MACs and addresses are samples: documentation-style or private
 * ranges, the same as firmware/tools/mock_server.py):
 *   - a home router 192.168.1.1 on the Ethernet port (DHCP gives the unit 192.168.1.57)
 *   - 2.4 GHz networks HomeWiFi (ch 6), Neighbour-5G (ch 11), CoffeeShop (ch 1, open)
 *   - HaLow networks (902-928 MHz, seen with region US or CA): "HaLowRouter" (a base unit running
 *     the factory defaults: password "halowrouter", ch 28 / 8 MHz, HaLow LAN 192.168.150.0/24;
 *     also answers as a mesh gateway with that mesh ID), a second BASE of that network on ch 44
 *     (same SSID, password and LAN, for a client that lists several BASEs) and "farm-gateway" (ch 44, SAE)
 *   - remote unit "halow-router-dd60": a HaLow client of SSID "HaLowRouter" / "halowrouter" (US),
 *     sharing its clients camera, nas (Ethernet) and tablet (Wi-Fi); a good link (-61/-58 dBm, 4-10 ms)
 *   - sample XIAO "halow-xiao-3f10": a second HaLow station of a unit's HaLow AP (max_stas 2 or
 *     more), sharing "field-laptop" on its USB network; a weak link (about -82 dBm, 30-58 ms) that
 *     now and then loses 20 % of its pings, and every fifth second all of them (no reply)
 *   - LAN devices: phone and laptop on Wi-Fi, a printer on an Ethernet LAN, "usb-pc" on USB.
 *   - with usb.mode "wan" the USB host is a phone running SegAP that routes for the unit: 10.48.1.1,
 *     which writes the static uplink address 10.48.1.2/24 into the unit (and leases that address to
 *     a unit whose USB uplink is a DHCP client)
 *     A unit with a HaLow uplink plays the remote role: tablet on Wi-Fi, camera and nas on
 *     Ethernet.
 * Links come up only when the configuration would really work (matching SSID / password /
 * region / channel, pins of the W5500 hat, DHCP on, ...); everything else reports "down" or
 * "not connected" exactly like the firmware does. Every network reaches the internet, so with
 * several uplinks each linked one passes its probes: it is checked for wan.ok_n rounds after
 * the start, then healthy.
 *
 * Plain ES2019, no modules, no libraries.
 */
(function () {
  'use strict';
  var HLR = window.HLR = window.HLR || {};

  var FW = '1.11.0';
  var ZERO = '0.0.0.0';
  var ZERO_MAC = '00:00:00:00:00:00';

  // ------------------------------------------------------------------ uplinks (config.h, uplinks.cpp)

  var UL_ORDER = ['eth', 'halow', 'wifi', 'usb'];   // the default wan.order
  var UL_KEYS = ['dhcp', 'ip', 'mask', 'gw', 'dns1', 'dns2'];   // one uplink's addressing
  var UL_LABEL = { eth: 'Ethernet', wifi: 'Wi-Fi client', halow: 'HaLow client', usb: 'USB host (phone)' };   // wanIfLabel
  var LAN_LABEL = { eth: 'Ethernet LAN', wifi: 'Wi-Fi AP LAN', halow: 'HaLow LAN', usb: 'USB LAN' };   // netLanLabel
  var TIER = { healthy: 3, checking: 2, failed: 1 };   // tierOf(): the other states are not usable
  var UL_RTT = { eth: [2, 24], wifi: [6, 36], halow: [17, 63], usb: [2, 41] };   // probe round trips (ms): gateway, internet
  var LINK_S = 3;            // start -> an uplink's link is up with its address (several uplinks)
  var ANTIFLAP_S = 10;       // automatic switches at least this far apart
  var BOOT_FAILBACK_S = 90;  // failback without the wan.failback_s hold this long after the start
  var COLD_BOOT_S = 30;      // a cold Wi-Fi standby is not wanted while the uplinks ahead still start
  function isUplink(c, k) {   // configIsUplink(): the interface is in a client role
    if (k === 'eth') return c.eth.mode === 'wan';
    if (k === 'wifi') return c.wifi.mode === 'sta' || c.wifi.mode === 'apsta';
    if (k === 'usb') return c.usb.mode === 'wan';
    return k === 'halow' && (c.halow.mode === 'sta' || c.halow.mode === 'mesh_point');
  }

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
  // usb.mode "wan": the host-side MAC is the unit's BT MAC (factory STA MAC + 2) made locally
  // administered (byte 0 |= 0x02), so the phone names the interface usbN on every kernel
  function usbWanHostMac(B) {
    var b = B.mac.sta.split(':').map(function (x) { return parseInt(x, 16); });
    b[5] = (b[5] + 2) & 255;
    b[0] |= 2;
    return b.map(function (x) { return ('0' + x.toString(16).toUpperCase()).slice(-2); }).join(':');
  }

  // ------------------------------------------------------------------ the simulated world

  var HOME = { gw: '192.168.1.1', mask: '255.255.255.0', ip: '192.168.1.57', dns: '192.168.1.1' };
  // the phone on the USB port in "wan" mode (SegAP: the phone is the router of the USB link)
  var USB_PHONE = { gw: '10.48.1.1', mask: '255.255.255.0', ip: '10.48.1.2', dns: '10.48.1.1' };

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
  var ALT_BASE = '7A:72:64:ED:C1:5A';   // the second BASE of the "HaLowRouter" network (channel 44)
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
      // alt: a second BASE of the same network; a client goes there only when its BASE selector moves it
      { ssid: 'HaLowRouter', bssid: ALT_BASE, rssi: -67, noise: -92, linkRssi: -69, linkNoise: -93, channel: 44,
        bw: 8, freq: 924000, sec: 'SAE', pass: 'halowrouter', regions: ['US', 'CA'], base: base, mesh: false, alt: true,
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

  // sample XIAO USB adapter: a HaLow station of a unit's HaLow AP, sharing a laptop on its USB network
  var XIAO = {
    name: 'halow-xiao-3f10', mac: '7A:72:64:ED:3F:10', rssi: -66, join: 40,
    devices: [{ mac: '02:5C:11:0A:00:01', ip: '192.168.191.100', iface: 'usb', host: 'field-laptop', dhcp: true, seen: 3 }]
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
             dhcp_end: '192.168.' + third + '.199', lease_min: 120, nat: true, isolate: false };
  }
  function addrDefaults() {
    return { dhcp: true, ip: '192.168.1.2', mask: '255.255.255.0', gw: '192.168.1.1', dns1: '1.1.1.1', dns2: '8.8.8.8' };
  }
  // the top-level keys mirror the primary uplink's addressing; ifs holds every uplink's own
  function wanDefaults() {
    var w = addrDefaults();
    w.order = UL_ORDER.slice();
    w.ifs = { eth: addrDefaults(), wifi: addrDefaults(), halow: addrDefaults(), usb: addrDefaults() };
    w.inet_probe = 'auto'; w.probe = ['1.1.1.1', '8.8.8.8']; w.probe_s = 5; w.fail_n = 3; w.ok_n = 3;
    w.failback_s = 60; w.wifi_standby = 'hot';
    return w;
  }
  // configDefaults() for the board; a stored demo config is laid over it
  function defaults(B) {
    var suffix = B.hostname.slice(-4).toUpperCase();
    var c = {
      sys: { hostname: B.hostname, admin_user: 'admin', admin_pass: 'admin', ntp: 'pool.ntp.org', tz: 'UTC0',
             remote_admin: false, dns_proxy: true, dns1: ZERO, dns2: ZERO, wan_watchdog_min: 0, mdns: true,
             share_clients: true, auto_update: false, update_hour: 4 },
      wan: wanDefaults(),
      eth: { mode: 'wan', chip: 'auto', lan: lanDefaults(110),
             pins: { cs: 42, sck: 41, mosi: 40, miso: 38, rst: 39, 'int': 4 }, spi_mhz: 20 },
      wifi: { mode: 'ap', ap_ssid: 'HaLowRouter-' + suffix, ap_pass: 'halowsetup', ap_channel: 6, ap_hidden: false,
              ap_max_clients: 8, lan: lanDefaults(4), sta_ssid: '', sta_pass: '', tx_power_qdbm: 0, blocked: [] },
      halow: { mode: 'ap', region: 'US', ssid: 'HaLowRouter', pass: 'halowrouter', channel: 28, bw: 8, max_stas: 8,
               tx_power_dbm: 0, beacon_tu: 0, dtim: 0, lan: lanDefaults(150), mesh_peers: ['', '', '', ''] },
      usb: { mode: 'off', offer_gateway: true, wan_admin: true, lan: lanDefaults(HLR.usbDefaultThird(B.mac.sta)) },   // this unit's own subnet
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
    // a config saved before 1.3.0 has only the top-level block, which addresses its one uplink
    if (!(cfg && isObj(cfg.wan) && isObj(cfg.wan.ifs))) {
      UL_ORDER.forEach(function (k) { UL_KEYS.forEach(function (f) { c.wan.ifs[k][f] = c.wan[f]; }); });
    }
    // merge() replaces arrays: a wan.order without "usb" (left out while the USB uplink is unused, or
    // from before it) gets it appended, as the firmware's parse does
    if (!Array.isArray(c.wan.order)) c.wan.order = UL_ORDER.slice();
    UL_ORDER.forEach(function (k) { if (!has(c.wan.order, k)) c.wan.order.push(k); });
    c.halow.region = String(c.halow.region || '').toUpperCase();
    ['eth', 'wifi', 'halow', 'usb'].forEach(function (k) { c[k].mode = lc(c[k].mode); });
    if (!Array.isArray(c.port_forwards)) c.port_forwards = [];
    if (!Array.isArray(c.halow.mesh_peers)) c.halow.mesh_peers = [];
    return c;
  }

  // ------------------------------------------------------------------ the model
  // One description of the unit, used by every endpoint so they agree with each other.

  // WAN watchdog (netLoop): with sys.wan_watchdog_min set, a unit with no uplink up reboots
  // (netRestart, reset reason "software") once that has lasted longer than the setting, so its
  // uptime never runs past one watchdog period. Whether an uplink comes up does not depend on
  // the uptime, so the model is built once and, if the watchdog would have fired, rebuilt with
  // the uptime folded into the period and the RAM state of the earlier run gone.
  var WD_BOOT_S = 3;   // boot -> first loop() pass that notes the WAN down

  // netUpstreamDnsFor(): the sys.dns override, else the uplink's static servers, else what its
  // lease gave, else public resolvers
  function dnsFor(M, k) {
    var c = M.c, x = M.ul[k];
    return [0, 1].map(function (i) {
      var over = i ? c.sys.dns2 : c.sys.dns1;
      if (nz(over)) return norm(over);
      if (x && !x.a.dhcp) { var s = i ? x.a.dns2 : x.a.dns1; if (nz(s)) return norm(s); }
      if (x && nz(x.learned[i])) return x.learned[i];
      return i ? '8.8.8.8' : '1.1.1.1';
    });
  }
  // switchReason() in uplinks.cpp: why the engine left cur for want
  function switchReason(M, cur, want) {
    var a = M.ul[cur];
    if (a.tier === M.ul[want].tier) return want + ' is ahead in wan.order';   // neither proven yet
    switch (a.state) {
      case 'failed': return cur + ' failed: ' + (M.probeOn ? 'internet' : 'gateway') + ' probe ' + M.c.wan.fail_n + 'x';
      case 'down': return cur + ' link down';
      case 'refused': return cur + ' refused: subnet overlaps a LAN';
      case 'checking': return cur + ' not healthy yet';
      default: return cur + ' unavailable';
    }
  }
  // the later of the switch at the start and the last one made at run time
  function lastSwitch(M, rt) {
    var r = rt.lastSwitch, b = M.bootSwitch;
    return r && (!b || r.at_s >= b.at_s) ? r : b;
  }

  function model(cfgIn, boardIn, rtIn) {
    var rt = rtIn || {};
    var M = model0(cfgIn, boardIn, rt);
    var min = Math.floor(Number(M.c.sys.wan_watchdog_min) || 0);
    M.wdRebooted = false;
    if (min > 0 && M.active !== 'none' && !M.wan.up && !M.wdUsbPaused) {
      var period = WD_BOOT_S + min * 60 + 1;   // "> min * 60000 ms" down, then restart
      if (M.up >= period) {
        var rt2 = {};
        Object.keys(rt).forEach(function (k) { rt2[k] = rt[k]; });
        rt2.uptimeS = M.up % period;
        rt2.pin = rt2.hold = '';
        rt2.switches = 0;
        rt2.lastSwitch = null;
        M = model0(cfgIn, boardIn, rt2);
        M.wdRebooted = true;
        M.wdUptime = period;   // the restart record's uptime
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

    // configUplinks(): the interfaces in a client role, in wan.order; the first is the primary
    M.order = c.wan.order.filter(function (k) { return isUplink(c, k); });
    M.role = has(M.order, 'halow') ? 'remote' : 'base';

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
      M.hnets.forEach(function (n) { if (n.ssid === c.halow.ssid && !n.alt) hn = n; });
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
      // the sample XIAO joins a HaLow AP that takes a second station
      h.xiao = h.dd60 && h.isAp && Number(c.halow.max_stas) >= 2 && lc(M.me) !== XIAO.name && up >= XIAO.join;
    }
    // several BASEs: the selector decides which AP of the network the station is on
    var lb = (c.halow.bases || []).map(function (x) { return String(x || '').toUpperCase(); });
    h.sel = h.started && h.isSta && lb.some(Boolean) ? selModel(M, c, lb, rt, up) : null;
    if (h.sel) {
      h.net = h.sel.air[h.sel.assoc] || null;
      h.connected = !!h.net;
    }
    M.halow = h;

    // ---- USB network adapter
    // rt.usbPaused ("maintenance" after POST /api/usb/flashmode, or "safe_mode"): usbnetBegin()
    // returns early for this boot, so the adapter never starts and no host can attach
    var paused = rt.usbPaused === 'maintenance' || rt.usbPaused === 'safe_mode' ? rt.usbPaused : null;
    // on: USB networking runs (lan: the unit is the USB host's router; wan: the USB host, a phone, is the
    // unit's uplink); lan / wan: the mode
    M.usb = { on: c.usb.mode === 'lan' || c.usb.mode === 'wan', lan: c.usb.mode === 'lan', wan: c.usb.mode === 'wan' };
    M.usb.paused = M.usb.on ? paused : null;
    M.usb.started = M.usb.on && !M.usb.paused;
    M.usb.link = M.usb.started && up >= LOCAL.usb.join;

    // ---- LANs (lanActive order: eth, wifi, halow, usb)
    M.lans = [];
    function addLan(iface, l, active, isUp) {
      if (!active) return;
      M.lans.push({ iface: iface, l: l, up: !!isUp });
    }
    addLan('eth', c.eth.lan, c.eth.mode === 'lan', e.present);
    addLan('wifi', c.wifi.lan, c.wifi.mode === 'ap' || c.wifi.mode === 'apsta', w.ap);
    addLan('halow', c.halow.lan, c.halow.mode === 'ap' || c.halow.mode === 'mesh_gw', h.lan && h.started);
    addLan('usb', c.usb.lan, M.usb.lan, M.usb.link);   // not in "wan" mode: then USB is an uplink
    M.lan = {};
    M.lans.forEach(function (x) { M.lan[x.iface] = x; });
    // netLanOverlap(): the LAN a subnet overlaps (compared with the shorter of the two masks)
    function lanOverlap(ip, mask) {
      var a = ipToInt(ip), m = ipToInt(mask), hit = '';
      if (!a) return '';
      M.lans.forEach(function (x) {
        var l = ipToInt(x.l.ip), mm = (m & ipToInt(x.l.mask)) >>> 0;
        if (!hit && ((a & mm) >>> 0) === ((l & mm) >>> 0)) hit = LAN_LABEL[x.iface];
      });
      return hit;
    }

    // ---- uplinks: every interface in a client role (uplinksDecide, the engine in uplinks.cpp)
    // The network each one joins: the home router on the Ethernet port, a 2.4 GHz or a HaLow network.
    // USB: present = configured and not paused (netUplinkPresent), so a phone not plugged in yet is
    // "down", not "absent"; the phone answers once the host has attached (LOCAL.usb.join)
    var reach = { eth: e.present ? HOME : null, wifi: w.connected ? w.net : null, halow: h.connected ? h.net : null,
                  usb: M.usb.wan && M.usb.started ? USB_PHONE : null };
    var started = { eth: e.present, wifi: w.started, halow: h.started, usb: M.usb.wan && M.usb.started };
    var L = {};
    M.order.forEach(function (k, i) {
      L[k] = { k: k, prio: i + 1, a: c.wan.ifs[k], present: !!started[k], net: reach[k],
               mac: B.mac[k === 'wifi' ? 'sta' : k] };
    });
    M.ul = L;
    M.present = M.order.filter(function (k) { return L[k].present; });
    // the engine runs with two or more present uplinks; the Morse backend has none
    M.multi = !B.morse && M.present.length >= 2;
    // configMeshGwNumbered: a mesh gateway with a number (halow.mesh_gw_id 1-4), Heltec only
    var numbered = !B.morse && c.halow.mode === 'mesh_gw' && c.halow.mesh_gw_id >= 1;
    M.probeOn = c.wan.inet_probe === 'on' || (c.wan.inet_probe !== 'off' && (M.order.length >= 2 || numbered));   // configInetProbeOn
    M.probeOnly = numbered && !M.multi && M.present.length >= 1;   // uplinksProbeOnly
    var okS = (Number(c.wan.ok_n) || 3) * (Number(c.wan.probe_s) || 5);   // wan.ok_n passed rounds make it healthy
    // A cold Wi-Fi standby (wan.wifi_standby) stays parked while another uplink will do; with
    // none it connects once the start-up time is over.
    M.coldEff = M.multi && c.wan.wifi_standby === 'cold' && !!L.wifi && L.wifi.present && M.present[0] !== 'wifi';
    var others = M.present.some(function (k) {
      var n = L[k].net;
      return k !== 'wifi' && n && !lanOverlap(L[k].a.dhcp ? n.ip : L[k].a.ip, L[k].a.dhcp ? n.mask : L[k].a.mask);
    });
    M.order.forEach(function (k) {
      var x = L[k], a = x.a, n = x.net;
      x.parkedUntil = k === 'wifi' && M.coldEff ? (others ? Infinity : COLD_BOOT_S) : 0;
      x.linkAt = n && x.present && x.parkedUntil !== Infinity ? x.parkedUntil + (M.multi ? LINK_S : 0) : null;
      if (k === 'usb' && x.linkAt != null) x.linkAt = Math.max(x.linkAt, LOCAL.usb.join);   // the host attaches first
      x.addr = a.dhcp ? (n ? [n.ip, n.mask, n.gw] : [ZERO, ZERO, ZERO]) : [norm(a.ip), norm(a.mask), norm(a.gw)];
      var linked = x.linkAt != null && up >= x.linkAt;
      // A lease inside a LAN's subnet is refused; the Wi-Fi client is parked for it, which
      // drops its link (single uplink: no engine, used as it is)
      x.overlap = M.multi && linked ? lanOverlap(x.addr[0], x.addr[1]) : '';
      x.link = linked && !(k === 'wifi' && x.overlap);
      if (!x.present) x.state = 'absent';
      else if (!M.multi) x.state = x.link ? 'healthy' : 'down';
      else if (x.overlap) x.state = 'refused';
      else if (up < x.parkedUntil) x.state = 'cold';
      else if (!x.link) x.state = 'down';
      else x.state = up < x.linkAt + okS ? 'checking' : 'healthy';
      x.tier = TIER[x.state] || 0;
      x.healthyAt = x.linkAt == null ? null : x.linkAt + okS;
      x.since = x.state === 'healthy' ? x.healthyAt : x.state === 'checking' || x.state === 'refused' ? x.linkAt
        : x.state === 'down' && x.parkedUntil && up >= x.parkedUntil ? x.parkedUntil : 0;
      // the netif's address: a lease while linked; a static one as configured (a Wi-Fi client's IP
      // only while connected); the DNS servers it came with
      x.ip = x.mask = x.gw = ZERO;
      x.learned = [ZERO, ZERO];
      if (!x.present) return;
      if (!a.dhcp) {
        x.mask = x.addr[1]; x.gw = x.addr[2];
        if (x.link || k !== 'wifi') x.ip = x.addr[0];
        if (x.link) x.learned = [norm(a.dns1), norm(a.dns2)];
      } else if (x.link) {
        x.ip = x.addr[0]; x.mask = x.addr[1]; x.gw = x.addr[2];
        x.learned = [n.dns, ZERO];
      }
    });
    if (L.wifi && !L.wifi.link) w.connected = false;   // parked by the engine, or not up yet

    // uplinksDecide(): the first present uplink, or the first configured one if none started;
    // selectActive(): with several, the best state (healthy > checking > failed), the earlier
    // one in wan.order on a tie, unless chosen with "Use now". Nothing usable keeps the one in
    // use. All links come up together, so after the start only a first uplink that is down or
    // refused hands over (the start switch).
    var first = M.present[0] || M.order[0] || 'none';
    M.active = M.best = first;
    M.pin = '';
    M.bootSwitch = null;
    M.failbackIn = null;
    if (M.multi) {
      var tb = 0;
      M.present.forEach(function (k) { if (L[k].tier > tb) { tb = L[k].tier; M.best = k; } });
      if (M.best !== first) M.bootSwitch = { from: first, to: M.best, reason: switchReason(M, first, M.best), at_s: L[M.best].linkAt };
      var pin = lc(rt.pin), hold = lc(rt.hold), fb = Number(c.wan.failback_s) || 0, b = L[M.best];
      if (pin && L[pin] && L[pin].tier >= 2) M.active = M.pin = pin;
      else if (hold && L[hold] && L[hold].tier >= 2 && L[hold].tier >= tb && (rt.holdUntilS == null || up < rt.holdUntilS)) M.active = hold;
      else M.active = M.best;
      // a later healthy uplink in use: the earlier one takes over once healthy for wan.failback_s
      if (M.active !== M.best && !M.pin && b.tier === 3 && fb && up >= BOOT_FAILBACK_S && b.healthyAt + fb > up) M.failbackIn = b.healthyAt + fb - up;
    }

    // ---- WAN: the active uplink
    var A = L[M.active];
    var wan = { iface: M.active, up: !!(A && A.link), ip: ZERO, mask: ZERO, gw: ZERO, learned: [ZERO, ZERO], mac: ZERO_MAC, netif: false };
    if (A && A.present) {
      wan.netif = true; wan.mac = A.mac; wan.ip = A.ip; wan.mask = A.mask; wan.gw = A.gw; wan.learned = A.learned;
    }
    wan.dns = dnsFor(M, M.active);
    wan.downS = M.active !== 'none' && !wan.up ? Math.max(0, up - WD_BOOT_S) : 0;
    M.wan = wan;
    // The WAN watchdog does not restart a unit whose only uplink is USB (no phone plugged in is not a
    // fault a restart fixes; the RC32's factory Ethernet WAN without the hat is absent, not present),
    // nor, with several, one running on USB with no other present uplink linked
    M.wdUsbPaused = (M.present.length > 0 && M.present.every(function (k) { return k === 'usb'; })) ||
      (M.multi && M.active === 'usb' && !M.present.some(function (k) { return k !== 'usb' && L[k].link; }));
    // the upstream side: a HaLowRouter base (shares its network list) reachable as our gateway
    M.upBase = null;
    if (M.active === 'halow' && wan.up && h.net && h.net.base &&
        inNet(wan.ip, BASE_LAN.ip, BASE_LAN.mask) && wan.gw === BASE_LAN.ip) M.upBase = h.net.base;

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
    if (h.dd60) place('halow', [{ mac: REMOTE.mac, host: REMOTE.name, rssi: REMOTE.rssi, dhcp: true, join: LOCAL.dd60Join }]
      .concat(h.xiao ? [{ mac: XIAO.mac, host: XIAO.name, rssi: XIAO.rssi, dhcp: true, join: XIAO.join }] : []));
    if (M.usb.started && M.usb.lan) place('usb', [LOCAL.usb]);
    devs.forEach(function (d, i) {
      d.seed = i + 1;
      if (d.iface === 'wifi') { d.state = 1; d.rssi = d.rssi + wob(d.seed, t, 2); }
      if (d.iface === 'usb') d.state = 1;
      if (d.iface === 'halow') {
        d.rssi = d.rssi + wob(d.seed, t, 2);
        if (h.isAp) { d.state = 2; d.aid = d.mac === XIAO.mac ? 2 : 1; d.noise = REMOTE.noise + wob(d.seed + 7, t, 1); }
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

  // ------------------------------------------------------------------ several BASEs (basesel.cpp)

  var BS_K = { pin_s: 50, pin_boot_s: 60, bl_short_s: 120, bl_gw_s: 300, bl_max_s: 1800, fresh_s: 120, scan_s: 25,
               scan_tries: 2, scan_dwell_ms: 60, fb_hold_s: 60, fb_confirm_s: 60, fb_period_s: 300,
               reassoc_every_s: 600, flap_n: 6, flap_win_s: 600, flap_pause_s: 300, stuck_reboot_s: 600, arm_max_s: 70 };
  var MOVE_PIN_S = 5, MOVE_ASSOC_S = 3;   // a move by hand to a BASE on the air: pinned, then associating

  // The selector of a HaLow client that lists BASEs (lb, upper case). Nothing fails in the simulated
  // world, so it moves only by hand (rt.basePin since uptime rt.baseMoveAt): pinned_wait, assoc_wait,
  // then on_base. A BASE that is not on the air times out after pin_s and is blacklisted (pin).
  function selModel(M, c, lb, rt, up) {
    var hpass = String(c.halow.pass == null ? '' : c.halow.pass), air = {};
    M.hnets.forEach(function (n) {   // the APs of our network on the air (they take our credentials)
      if (n.ssid === c.halow.ssid && has(n.regions, c.halow.region) &&
          (n.sec === 'OPEN' ? !hpass : (n.pass ? hpass === n.pass : hpass.length >= 8))) air[n.bssid] = n;
    });
    var ok = lb.filter(function (b) { return b && air[b]; });   // listed first, then (bases_only off) by signal
    if (!c.halow.bases_only) {
      Object.keys(air).sort(function (a, b) { return air[b].rssi - air[a].rssi; }).forEach(function (b) { if (!has(ok, b)) ok.push(b); });
    }
    var s = { lb: lb, air: air, manual: !!rt.baseManual, bl: {}, assoc: '', left: null, busy: 0, why: 'first BASE in the list' };
    var bl = rt.baseBl || {};
    Object.keys(bl).forEach(function (b) { if (bl[b].until > up) s.bl[b] = bl[b]; });
    var pin = String(rt.basePin || '').toUpperCase(), e = up - (Number(rt.baseMoveAt) || 0);
    if (pin && !air[pin] && e >= BS_K.pin_s) {   // pin timeout
      var until = Number(rt.baseMoveAt) + BS_K.pin_s + BS_K.bl_short_s;
      if (until > up) s.bl[pin] = { until: until, why: 'pin' };
      s.pinFail = true;
      s.manual = false;
      pin = '';
    }
    s.pin = pin || ok[0] || '';
    if (pin) s.why = 'moved by hand';
    if (!s.pin) {   // nothing to go to: the pin cycles through the listed BASEs
      var l = lb.filter(Boolean);
      s.state = 'no_candidate';
      s.pin = l[Math.floor(up / BS_K.pin_s) % l.length];
      s.why = 'no BASE of this network is on the air';
    } else if (pin && (!air[pin] || e < MOVE_PIN_S)) {
      s.state = 'pinned_wait';
      s.left = Math.max(0, BS_K.pin_s - e);
      s.busy = air[pin] ? MOVE_PIN_S + MOVE_ASSOC_S - e : s.left;
    } else if (pin && e < MOVE_PIN_S + MOVE_ASSOC_S) {
      s.state = 'assoc_wait';
      s.assoc = pin;
      s.busy = MOVE_PIN_S + MOVE_ASSOC_S - e;
    } else {
      s.state = 'on_base';
      s.assoc = s.pin;
    }
    return s;
  }

  // halow.base (baseSelStatusJson)
  function baseObj(M, c, rt) {
    var s = M.halow.sel, up = M.up, t = M.t, names = c.halow.base_names || [], shown = s.assoc || s.pin;
    var li = s.lb.indexOf(shown), a = s.air[shown], ok = s.state === 'on_base', probeS = Number(c.wan.probe_s) || 5;
    var lm = rt.lastBaseMove || null, rounds = Math.floor(up / probeS);
    function cand(idx, b) {
      var n = s.air[b], bl = s.bl[b];
      return { idx: idx, bssid: b, name: idx ? String(names[idx - 1] || '') : '', listed: !!idx, current: b === s.pin,
               seen: n ? 'fresh' : 'unknown', seen_s: n ? (t + (idx || 0)) % 20 : null, misses: 0,
               rssi: n ? n.rssi + wob(40 + (idx || 5), t, 2) : null, chan: n ? n.channel : null,
               bl_s: bl ? bl.until - up : 0, bl_why: bl ? bl.why : null, strikes: 0 };
    }
    var cands = [];
    s.lb.forEach(function (b, i) { if (b) cands.push(cand(i + 1, b)); });
    Object.keys(s.air).forEach(function (b) { if (!has(s.lb, b)) cands.push(cand(null, b)); });
    var moves = Number(rt.baseMoves) || 0;
    return {
      state: s.state, paused_by: null, why: s.why, boot: 'first', pin: s.pin, pin_at_s: lm ? lm.at_s : 0,
      drv_pin: s.pin, drv_pin_at_s: lm ? lm.at_s : 0, bssid: s.assoc || ZERO_MAC,
      name: li >= 0 ? String(names[li] || '') : '', idx: li >= 0 ? li + 1 : null, chan: a ? a.channel : null,
      rssi: a ? a.linkRssi + wob(31, t, 2) : null, health: ok ? 'ok' : s.assoc ? 'checking' : 'down', signal: 'gw',
      bad_s: 0, fail_s: Number(c.halow.fail_s) || 40, bases_only: !!c.halow.bases_only, bases_only_suspended: false,
      failback: !!c.halow.failback, manual: s.manual,
      default_creds: (c.halow.ssid === 'HaLowRouter' || c.halow.pass === 'halowrouter') && !c.halow.bases_only,
      stuck_s: 0, pin_left_s: s.left, next_try_s: null, failback_in_s: null, unassoc_at_s: lm ? lm.at_s : null,
      crash_guard: { count: 0, tripped: false },
      probe: { engine: 'ok', signal: 'gw', gw_ok: s.assoc ? (ok ? 1 : 0) : -1, inet_ok: -1,
               gw_rtt_ms: ok ? UL_RTT.halow[0] + wob(62, t, 1) : null, inet_rtt_ms: null,
               gw_age_ms: ok ? 1000 + (t % probeS) * 1000 : null, inet_age_ms: null, rounds: rounds, paused_rounds: 0,
               sent: rounds + moves, ok: rounds, quiet: false },
      moves: moves, failovers: 0, failbacks: 0, manual_moves: moves, pin_fails: s.pinFail ? 1 : 0, retarget_fails: 0,
      repins: 0, reassocs: 0, no_cand: s.state === 'no_candidate' ? 1 : 0, cycles: 0, cycle_pins: 0, scans: 0,
      scan_fails: 0, scan_busy: 0, recovered: 0, paused: 0, queue_drops: 0, last_scan: null, last_fail: null,
      last_move: lm, cands: cands, faults: [], k: clone(BS_K)
    };
  }

  // ------------------------------------------------------------------ /api/status

  // Several gateways on one mesh: the other gateways of the factory mesh "HaLowRouter" (the world of
  // mock_server.py --mesh). Gateway 3 has no internet; a mesh point has not heard it for 55 s.
  var MESH_GWS = [
    { id: 1, name: 'halow-router-1a20', mac: '7A:72:64:ED:1A:20', prio: 5, inet: true, pool: [100, 124], up0: 86400 },
    { id: 2, name: 'halow-router-2b31', mac: '7A:72:64:ED:2B:31', prio: 5, inet: true, pool: [125, 149], up0: 51200 },
    { id: 3, name: 'halow-router-3c42', mac: '7A:72:64:ED:3C:42', prio: 5, inet: false, pool: [150, 174], up0: 7300 }];

  // The gateways this unit hears (gws[] before states): on the factory mesh only, without itself.
  function meshHeard(c, M) {
    var h = c.halow, gw = h.mode === 'mesh_gw', mn = M.hnets[0], hl = M.halow;
    var on = gw ? hl.started && h.ssid === mn.ssid && String(h.pass) === mn.pass && has(mn.regions, h.region) &&
                  Number(h.channel) === mn.channel && hl.chan && hl.chan[1] === mn.bw : hl.started && hl.connected;
    if (!on) return [];
    var net = gw ? norm(h.lan.ip).split('.').slice(0, 3).join('.') : '192.168.150';
    return MESH_GWS.filter(function (g) { return !(gw && g.id === h.mesh_gw_id); }).map(function (g) {
      var age = g.id === 3 ? (gw ? 7 : 55) : (M.up + g.id) % 5;
      return { id: g.id, name: g.name, ip: net + '.' + g.id, mac: g.mac, prio: g.prio, inet: g.inet, pool: g.pool.slice(),
               age_s: age, up_s: g.up0 + M.up, rx: Math.floor((g.up0 + M.up) / 5), loss_pct: 0, reboots: 0 };
    });
  }
  // mgTierOf(): 0 not heard for fail_s, 1 no internet, 2 unknown, 3 internet (no conflicts in this world)
  function meshTier(c, g) { return g.age_s >= (c.halow.fail_s || 40) ? 0 : g.inet ? 3 : g.inet === false ? 1 : 2; }
  // mgBest() with mgBetter(): tier, the mesh_select preference, prio, then the number
  function meshBest(c, gws, except) {
    var pref = String(c.halow.mesh_select), b = null;
    gws.forEach(function (g) {
      if (g === except || meshTier(c, g) === 0) return;
      var k = function (x) { return [-meshTier(c, x), pref === String(x.id) ? 0 : 1, x.prio, x.id]; };
      var ka = k(g), kb = b && k(b), i = 0;
      while (kb && i < 4 && ka[i] === kb[i]) i++;
      if (!b || (i < 4 && ka[i] < kb[i])) b = g;
    });
    return b;
  }
  // the point's selection: the gateway chosen with Use while usable (rt.meshPin), else the best
  function meshSel(c, gws, pin) {
    var p = null;
    gws.forEach(function (g) { if (pin && g.id === pin && meshTier(c, g) >= 2) p = g; });
    return p || meshBest(c, gws, null);
  }

  // halow.mesh (meshgwStatusJson), Heltec mesh modes
  function meshObj(c, M) {
    var h = c.halow, gw = h.mode === 'mesh_gw', fault = { mode: 'none', arg: '', left_s: 0 };
    if (gw && !(h.mesh_gw_id >= 1)) return { role: 'gw', multi: false };
    var sel = String(h.mesh_select == null ? 'auto' : h.mesh_select);
    if (!gw && sel === 'off') return { role: 'point', multi: false, select: 'off' };
    var gws = meshHeard(c, M), n = gws.length, rt = M.rt || {}, up5 = Math.floor(M.up / 5);
    var cur = gw ? null : meshSel(c, gws, Number(rt.meshPin) || 0);
    var rows = gws.map(function (g) {
      var t = meshTier(c, g), r = { id: g.id, name: g.name, ip: g.ip, mac: g.mac, prio: g.prio, inet: g.inet, pool: g.pool,
                                    age_s: g.age_s, up_s: g.up_s, rx: g.rx, loss_pct: 0, reboots: 0 };
      if (!gw) r.tier = t;
      r.state = t === 0 ? 'stale' : gw ? 'fresh' : g === cur ? 'selected' : 'standby';
      r.conflict = '';
      return r;
    });
    if (gw) {
      var k = h.mesh_gw_id, lo = 100 + 25 * (k - 1), oct = function (ip) { return Number(String(ip).split('.')[3]) || 0; };
      // mgInetEval: no WAN link; the internet probe not running; any present uplink healthy
      var inet = !(M.wan && M.wan.up) ? [false, 'link'] : !M.probeOn || !(M.multi || M.probeOnly) ? [null, 'off']
        : M.present.some(function (u) { return M.ul[u].state === 'healthy'; }) ? [true, 'probe']
        : M.present.some(function (u) { return M.ul[u].state === 'checking'; }) ? [null, 'starting'] : [false, 'probe'];
      return { role: 'gw', multi: true, gw_id: k, prio: h.mesh_prio == null ? 5 : h.mesh_prio, share: [lo, lo + 24],
               pool: [oct(h.lan.dhcp_start), oct(h.lan.dhcp_end)], inet: inet[0], inet_basis: inet[1],
               listening: true, error: '',
               announce: { tx: up5, tx_err: 0, rx: n * up5, bad: 0, self: 0, rx_drop: 0, cb_fail: 0 },
               gws: rows, conflict: '', conflicts: [], fault: fault,
               dhcp: { filter: true, layout_ok: true, nodes: 1, offers: 3 + Math.floor(M.up / 600), passed: 9 + Math.floor(M.up / 120),
                       acks: 3 + Math.floor(M.up / 600), naks: 0, drop_sid: n ? Math.floor(M.up / 300) : 0, drop_slice: 0,
                       drop_other: 0, purged: n ? Math.floor(M.up / 900) : 0, swept: 0, foreign: '' },
               report: { rx: n ? Math.floor(M.up / 30) : 0, rx_nr: n ? Math.floor(M.up / 60) : 0, net_tx: 0 } };
    }
    // a point: inactive until a gateway is heard (applied_gw is then the HaLow netif's DHCP gateway)
    var hg = cur ? cur.ip : M.ul.halow && M.ul.halow.gw && M.ul.halow.gw !== '0.0.0.0' ? M.ul.halow.gw : '';
    var last = cur ? rt.meshLast || { from: '', to: cur.ip, reason: 'first selection', at_s: Math.min(41, M.up) } : null;
    return { role: 'point', multi: !!cur, select: sel, listening: true, active: !!cur, error: '',
             failback_s: h.mesh_failback_s == null ? 60 : h.mesh_failback_s, fail_s: h.fail_s == null ? 40 : h.fail_s,
             selected: cur ? cur.ip : null, selected_id: cur ? cur.id : 0, selected_name: cur ? cur.name : '',
             pinned: cur && cur.id === Number(rt.meshPin) ? cur.id : 0, applied_gw: hg, lease_from: n ? '192.168.150.1' : '',
             failback_in_s: null, switches: cur ? 1 + (Number(rt.meshSwitches) || 0) : 0,
             last_switch: last ? { from: last.from, to: last.to, reason: last.reason, at_s: last.at_s } : null,
             reasserts: 0, gw_overwrites: 0, addr_changes: 0, dns_reasserts: 0, dhcp_keys_erased: cur ? 1 : 0,
             wd: { reselects: 0, preqs: 0 }, path: { preqs: cur ? 1 : 0, last_why: cur ? 'gateway switch' : '', repeer_armed: false, repeer_fails: 0 },
             renew: { pending: false, last_err: 0, retried: 0, gave_up: 0 }, announce: { rx: n * up5, bad: 0, self: 0, rx_drop: 0, cb_fail: 0 },
             report: { tx: cur ? Math.floor(M.up / 30) : 0, tx_nr: n ? Math.floor(M.up / 60) : 0 },
             gws: rows, conflict: '', conflicts: [], fault: fault };
  }

  // rev: an id of the saved config (the firmware's is an HMAC under a per-unit salt; any stable hash will do here)
  function configRev(c) {
    var t = JSON.stringify(HLR.exportConfig(c)), a = 0x811c9dc5, b = 0x01000193;
    for (var i = 0; i < t.length; i++) { a = Math.imul(a ^ t.charCodeAt(i), 16777619) >>> 0; b = Math.imul(b ^ t.charCodeAt(i), 2246822519) >>> 0; }
    return ('0000000' + a.toString(16)).slice(-8) + ('0000000' + b.toString(16)).slice(-8);
  }

  function caps(B) {
    return { halow_modes: B.halowModes.slice(), regions: B.regions ? B.regions.slice() : null, wifi: B.wifi,
             eth: B.eth, halow_scan: true, max_uplinks: B.morse ? 1 : 4, halow_bases: 4, halow_scan_async: true,
             mesh_gw_max: B.morse ? 0 : 4, lora: true, lora_chip: HLR.loraChip(B.name), gps: true, display: B.name !== 'xiao',
             gps_set: true, lan_isolate: true, wifi_blocked: B.wifi,
             usb_modes: B.morse ? ['off', 'lan'] : ['off', 'lan', 'wan'],   // configUsbModeAllowed
             mgmt: { api: 1, sign: true, enc: true, confirm: true, check: true, rev: true, mask: true, fw_verify: true, tunnel: true, ota: true } };
  }

  // ------------------------------------------------------------------ GPS (gps.cpp fill)
  // The demo world's receiver: found 3 s after boot on GPIO 44 at 9600 baud, a 3D fix after 25 s, at
  // a made-up spot (Golden Gate Park, San Francisco) that drifts by a metre or two.
  var GPS_SPOT = { lat: 37.7694, lon: -122.4862, alt: 64 };
  function gpsStatus(c, M, rtx) {
    var g = c.gps, up = M.up, t = M.t, run = g.enabled && up >= 3, fix = run && up >= 25;
    var nowS = Math.floor(Number(rtx.nowS) || 0);
    var o = { enabled: !!g.enabled, state: !g.enabled ? 'off' : run ? 'running' : 'searching', detected: run, auto_pins: g.pins.rx < 0,
              rx_pin: run ? (g.pins.rx >= 0 ? g.pins.rx : 44) : g.pins.rx, tx_pin: g.pins.rx >= 0 ? g.pins.tx : -1,
              baud: run ? (g.baud || 9600) : g.baud, en_pin: g.pins.en, fix: fix, fix_type: fix ? '3d' : 'none', quality: fix ? 1 : 0 };
    var r7 = function (x) { return Math.round(x * 1e7) / 1e7; };
    if (fix) {
      o.lat = r7(GPS_SPOT.lat + wob(1, t, 12) * 1e-6); o.lon = r7(GPS_SPOT.lon + wob(2, t, 15) * 1e-6);
      o.alt_m = GPS_SPOT.alt + wob(3, t, 2) / 2; o.speed_kmh = 0; o.course_deg = null; o.fix_age_s = 0;
      o.hdop = 0.9 + Math.abs(wob(4, t, 3)) / 10;
    } else {
      o.lat = o.lon = o.alt_m = o.speed_kmh = o.course_deg = o.fix_age_s = o.hdop = null;
    }
    o.sats_used = fix ? 9 + wob(5, t, 1) : 0;
    o.sats_view = run ? Math.min(up, 16) + wob(6, t, 1) : 0;
    o.utc = fix && nowS > 1700000000 ? nowS : null;
    o.antenna = run ? 'ok' : null;
    o.set_clock = !!g.set_clock;
    o.clock_set = false;   // the demo world has NTP
    o.sentences = run ? (up - 3) * 6 : 0;
    o.checksum_errors = 0;
    var h = rtx.gpsHost, ha = h ? Math.floor((Date.now() - h.at) / 1000) : 0;   // POST /api/gps/position, good for ttl_s
    o.host = h && ha < h.ttl_s ? { lat: r7(h.lat), lon: r7(h.lon), alt_m: h.alt_m == null ? null : h.alt_m,
                                   acc_m: h.acc_m == null ? null : h.acc_m, age_s: h.age_s + ha, src: h.src } : null;
    return o;
  }

  // ------------------------------------------------------------------ LoRa (lora.cpp loraStatusJson)

  // The LoRa settings of a demo config (the board's factory defaults under the stored ones), the
  // radio settings they give (loraRf with the HaLow channel's centre) and the radio's state: on the
  // XIAO a running HaLow module holds the shared MISO line, so the SX1262 cannot be read.
  var SX_MISO_ERR = "SX1262 not readable: the running HaLow module holds the shared MISO line (GPIO8), so on this board " +
                    "LoRa works only with HaLow off (or with a resistor in the HaLow module's MISO, see docs/LORA.md)";
  function loraModel(cfg, B, c) {
    var l = merge(HLR.defaults(B.name).lora, (cfg && cfg.lora) || {});
    var cc = clone(c); cc.lora = l;
    var rc = regChannel(c.halow.region, c.halow.channel, c.halow.bw);
    var chan = rc ? { centre: rc[2], width: rc[1] * 1000 } : null;
    var rf = HLR.loraRf(cc, B.name, chan);
    var mac = B.mac.sta.split(':');
    var L = { l: l, rf: rf, chip: HLR.loraChip(B.name), node: (mac[3] + mac[4] + mac[5]).toUpperCase(), state: 'off', err: '', overlap: false };
    if (!l.enabled) return L;
    if (B.name === 'xiao' && c.halow.mode !== 'off') { L.state = 'error'; L.err = SX_MISO_ERR; }
    else L.state = 'ready';
    L.overlap = c.halow.mode !== 'off' && !!chan && Math.abs(rf.freqKhz - chan.centre) < chan.width / 2 + rf.bwHz / 2000;
    return L;
  }
  function khz(hz) { return hz % 1000 ? (hz / 1000).toFixed(1) : String(hz / 1000); }
  function loraPeers(B, M) {   // the units whose beacons this one hears (a BASE and a REMOTE of the demo world)
    var up = M.up, t = M.t;
    var base = B.name === 'xiao'
      ? { node_id: '9DDD60', name: 'halow-router-dd60', role: 'base', fw: FW, online: true, age_s: 4 + t % 10, rssi: -52.5,
          halow_up: true, wan_up: true, wan: 'ethernet', remote_cmds: true, uptime_s: 86400 * 3 + 7200 + up }
      : { node_id: '4E9A1C', name: 'halow-router-9a1c', role: 'base', fw: FW, online: true, age_s: 6 + t % 10, rssi: -48.5,
          halow_up: true, wan_up: true, wan: 'ethernet', remote_cmds: true, uptime_s: 86400 * 3 + 7200 + up };
    var remote = { node_id: '77C4A1', name: 'barn-remote', role: 'remote', fw: FW, online: true, age_s: 3 + (t + 5) % 10, rssi: -91,
                   halow_up: false, wan_up: false, wan: 'none', remote_cmds: true, uptime_s: 5400 + up };
    return [base, remote];
  }
  function loraStatus(cfg, B, c, M, rt) {
    var L = loraModel(cfg, B, c), l = L.l, rf = L.rf, on = L.state === 'ready', t = M.t, up = M.up;
    var o = { enabled: !!l.enabled, mode: rf.mode, state: L.state };
    if (L.err) o.error = L.err;
    o.detected = on;
    o.chip = L.chip;
    o.node_id = L.node;
    o.region = c.halow.region;
    o.modem = rf.flrc ? 'flrc' : 'lora';
    o.freq_khz = rf.freqKhz;
    o.bw_khz = rf.bwHz / 1000;
    if (rf.flrc) o.flrc_kbps = rf.flrcKbps;
    else { o.sf = rf.sf; o.cr = rf.cr; }
    if (rf.preset) o.preset = rf.preset;
    o.tx_dbm = rf.dbm;
    o.halow_overlap = L.overlap;
    var lp = (rt && rt.lora) || {};   // what the demo's pings and commands added since page load
    if (rf.mode === 'meshcore') {
      if (!on) return o;
      var mc = l.meshcore, k = Math.floor(up / 60);
      o.meshcore = {
        name: mc.name || c.sys.hostname, public_key: '5c1f0a9e' + B.mac.sta.replace(/:/g, '').toLowerCase() + '00'.repeat(22),
        rx_packets: 41 + k, rx_errors: 1, tx_packets: 17 + Math.floor(k / 2), tx_errors: 0, forwarded: 15 + Math.floor(k / 2),
        flood_rx: 30 + k, direct_rx: 11, flood_tx: 14 + Math.floor(k / 2), direct_tx: 3, adverts_sent: 2 + (lp.adverts || 0),
        air_time_s: 9 + Math.floor(k / 6), duty_cycle_pct: 50, free_packets: 16, stack_free_b: 3120,
        next_advert_s: Math.max(1, mc.advert_h * 3600 - up),
        bridge: { enabled: !!mc.bridge, port: 5357, tx: mc.bridge ? 12 + Math.floor(k / 3) : 0, rx: mc.bridge ? 9 + Math.floor(k / 3) : 0,
                  dup: mc.bridge ? 3 : 0, drop: 0,
                  peers: mc.bridge && c.halow.mode !== 'off' ? [{ ip: B.name === 'xiao' ? '192.168.150.1' : '192.168.150.100', age_s: 8 + t % 20, rx: 9 + Math.floor(k / 3) }] : [] },
        neighbours: [
          { name: 'Hilltop RPT', key: 'a1b2c3d4e5f6', type: 'repeater', hops: 0, via_bridge: false, rssi: -97, snr: 4.25, age_s: 640 + t, adverts: 3 },
          { name: 'Field T-Deck', key: '77e01c9a4410', type: 'companion', hops: 2, via_bridge: !!mc.bridge, age_s: 95 + t, adverts: 1 }]
      };
      if (o.meshcore.neighbours[1].via_bridge === false) o.meshcore.neighbours[1].rssi = -112, o.meshcore.neighbours[1].snr = -6.5;
      return o;
    }
    var link = rf.mode === 'link', n = on ? Math.floor(up / (link ? l.link.beacon_s : 60)) : 0;
    o.rx_packets = on ? (link ? 2 * n : 4) + (lp.rx || 0) : 0;
    o.rx_errors = 0;
    o.tx_packets = on ? (link ? n : 3) + (lp.tx || 0) : 0;
    o.pings_answered = on && !link ? 1 : 0;
    if (on) {
      o.last_rssi = -48.5;
      o.last_snr = rf.flrc ? null : 11.25;
      o.last_rx_age_s = link ? (6 + t) % l.link.beacon_s : 12 + t;
      o.last_from = B.name === 'xiao' ? 'halow-router-dd60' : 'halow-router-9a1c';
    } else { o.last_rssi = null; o.last_snr = null; }
    o.ping = { sent: lp.pingSent || 0, ok: lp.pingOk || 0 };
    if (lp.pingOk) {
      o.ping.last_rtt_ms = lp.lastRtt; o.ping.peer_rssi = -47; o.ping.peer_snr = rf.flrc ? 0 : 11.5; o.ping.peer = o.last_from;
    }
    if (!link) return o;
    o.link = { key: l.link.key ? 'own' : 'halow', remote_cmds: !!l.link.remote_cmds, beacon_s: l.link.beacon_s,
               beacons_tx: n, beacons_rx: 2 * n, auth_fail: 0, cmds_rx: 0, cmds_tx: lp.cmds || 0, peers: on ? loraPeers(B, M) : [] };
    return o;
  }
  // the last sentences an L76K sends for status.gps g (GET /api/gps/raw), with good checksums
  HLR.gpsNmea = function (g) {
    function sum(s) { var x = 0; for (var i = 0; i < s.length; i++) x ^= s.charCodeAt(i); return ('0' + x.toString(16).toUpperCase()).slice(-2); }
    function nm(s) { return '$' + s + '*' + sum(s); }
    function dm(v, w) { var a = Math.abs(v), d = Math.floor(a), m = (a - d) * 60; return ('00' + d).slice(-w) + (m < 10 ? '0' : '') + m.toFixed(5); }
    var d = new Date((g.utc || 1796700000) * 1000), p2 = function (n) { return ('0' + n).slice(-2); };
    var hms = p2(d.getUTCHours()) + p2(d.getUTCMinutes()) + p2(d.getUTCSeconds()) + '.000';
    var dmy = p2(d.getUTCDate()) + p2(d.getUTCMonth() + 1) + p2(d.getUTCFullYear() % 100);
    var f = g.fix, la = f ? dm(g.lat, 2) + ',' + (g.lat < 0 ? 'S' : 'N') : ',', lo = f ? dm(g.lon, 3) + ',' + (g.lon < 0 ? 'W' : 'E') : ',';
    return [nm('GNGGA,' + hms + ',' + la + ',' + lo + ',' + (f ? 1 : 0) + ',' + ('0' + g.sats_used).slice(-2) + ',' + (f ? g.hdop.toFixed(1) : '') + ',' +
               (f ? g.alt_m.toFixed(1) : '') + ',M,-28.0,M,,'),
            nm('GNGSA,A,' + (f ? 3 : 1) + ',05,13,15,18,20,23,29,,,,,,1.6,' + (f ? g.hdop.toFixed(1) : '') + ',1.3,1'),
            nm('GPGSV,3,1,' + ('0' + Math.max(0, g.sats_view - 4)).slice(-2) + ',05,48,195,38,13,62,045,41,15,33,290,35,18,21,091,29,0'),
            nm('BDGSV,1,1,04,08,41,118,33,13,27,212,30,24,55,320,36,26,12,061,22,0'),
            nm('GNRMC,' + hms + ',' + (f ? 'A' : 'V') + ',' + la + ',' + lo + ',0.00,,' + dmy + ',,,' + (f ? 'A' : 'N') + ',V'),
            nm('GNVTG,,T,,M,0.00,N,0.00,K,' + (f ? 'A' : 'N')),
            nm('GNZDA,' + hms + ',' + p2(d.getUTCDate()) + ',' + p2(d.getUTCMonth() + 1) + ',' + d.getUTCFullYear() + ',00,00'),
            nm('GPTXT,01,01,01,ANTENNA OK')];
  };
  HLR.loraModel = function (cfg, board) {
    var B = BOARDS[boardOf(board)], c = canon(cfg, B);
    return loraModel(cfg, B, c);
  };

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

  // netWifiStaReason(): why the Wi-Fi client is not connected (an AP + client searches the AP's channel only)
  function wifiReason(c, w) {
    var r = w.reason || 0;
    if (!r) return '';
    if (r === 201) return c.wifi.mode === 'apsta' ? 'not found on channel ' + c.wifi.ap_channel : 'not found';
    if (r === 15 || r === 204) return 'wrong password';
    return 'reason ' + r;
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
    // why the firmware restarted itself (netRestart); without a record, the reset reason
    var lr = rtx.lastRestart;
    sys.last_restart = M.wdRebooted ? { cause: 'wan_wd', uptime_s: M.wdUptime }
      : lr && lr.cause ? { cause: String(lr.cause), uptime_s: Math.floor(Number(lr.uptimeS) || 0) }
      : { cause: sys.reset_reason, uptime_s: null };
    if (rtx.configWarning) sys.config_warning = String(rtx.configWarning);
    sys.temp_c = f32(B.temp + wob(5, t, 4) / 10);
    // NTP starts once the WAN is up (timeAndMdnsLoop)
    sys.time = wan.up && c.sys.ntp && nowS > 1700000000 ? nowS : 0;
    sys.board = B.name;
    sys.halow_backend = B.backend;
    sys.image_tag = 'HLRBOARD=' + B.name + ';HLRHALOW=' + B.backend + ';';
    sys.mac = B.mac.sta;   // the factory STA MAC, also the USB serial number (12 hex digits)
    sys.default_pass = c.sys.admin_pass === 'admin';   // still the factory admin password
    sys.halow_default_creds = HLR.halowDefaultCreds(c);   // the HaLow password is masked in the config (1.9)
    sys.caps = caps(B);
    // signed management (1.9, mgmt.cpp / cfgsafe.cpp): the demo unit is not paired, nothing waits for a confirm
    var ppLeft = Math.max(0, 1800 - M.up),
        ppBlocked = c.sys.mgmt_parent_pair === false ? 'disabled' : !ppLeft ? 'expired' : sys.default_pass ? 'default_pass' :
                    sys.halow_default_creds ? 'default_halow' : '';
    sys.mgmt = { paired: false, kid: null, auth_fail: 0, last_ok_s: null, fm: B.mac.sta.replace(/:/g, ''),
                 parent_pair: { enabled: c.sys.mgmt_parent_pair !== false, open: !ppBlocked, remaining_s: ppLeft, blocked: ppBlocked },
                 // 1.10: management tunnels through this unit (tunnel.cpp): none in the demo
                 tunnel: { leases: 0, conns: 0, refused: 0, bytes_in: 0, bytes_out: 0, opened: 0, port: 0, list: [] } };
    sys.config_pending = null;
    sys.restart_pending = false;
    sys.rev = configRev(c);
    sys.boot = M.bootId || (M.bootId = ('0000000' + Math.floor(Math.random() * 4294967296).toString(16)).slice(-8));   // 1.10

    var out = { sys: sys, mem: memObj(M, heap) };

    // WAN: the active uplink (addUplinkStatus); default_if = where the default route is
    var A = M.ul[M.active];
    out.wan = { iface: wan.iface, up: wan.up, proto: (A ? A.a.dhcp : c.wan.dhcp) ? 'dhcp' : 'static', ip: wan.ip,
                mask: wan.mask, gw: wan.gw, dns1: wan.dns[0], dns2: wan.dns[1], down_s: wan.downS, multi: M.multi,
                probe_only: M.probeOnly, default_if: wan.up ? M.active : 'none' };
    if (M.multi) {
      var last = lastSwitch(M, rtx);
      out.wan.primary = M.present[0];
      out.wan.health = { healthy: 'ok', checking: 'checking', failed: 'failed' }[A.state] || 'down';
      out.wan.pinned = M.pin;
      out.wan.inet_probe = M.probeOn;
      out.wan.switches = (M.bootSwitch ? 1 : 0) + (Number(rtx.switches) || 0);
      out.wan.last_switch = last ? { from: last.from, to: last.to, reason: last.reason, at_s: last.at_s } : null;
      out.wan.failback_in_s = M.failbackIn;
    }

    // Uplinks in priority order. With one in use, only it (its state is its link) and any whose
    // interface did not start; with several, the engine's view of each (uplinksStatusJson).
    var probeS = Number(c.wan.probe_s) || 5;
    out.uplinks = M.order.filter(function (k) { return M.multi || k === M.active || !M.ul[k].present; }).map(function (k, i) {
      var x = M.ul[k], d = M.multi || k === M.active ? dnsFor(M, k) : [ZERO, ZERO];
      var o = { iface: k, prio: x.prio, active: k === M.active, state: x.state, link: x.link, proto: x.a.dhcp ? 'dhcp' : 'static',
                ip: x.ip, mask: x.mask, gw: x.gw, dns1: d[0], dns2: d[1] };
      if (!M.multi && !M.probeOnly) {   // nothing is probed (probe-only: a numbered mesh gateway's one uplink is)
        o.gw_ok = null; o.gw_rtt_ms = null; o.inet_ok = null; o.inet_rtt_ms = null;
        return o;
      }
      var probing = x.tier > 0, rounds = probing ? Math.floor((M.up - x.linkAt) / probeS) : 0, rtt = UL_RTT[k];
      var inet = probing && M.probeOn;
      o.gw_ok = probing ? true : null;
      o.gw_rtt_ms = probing ? rtt[0] + wob(61 + i, t, 1) : null;
      o.inet_ok = inet ? true : null;
      o.inet_rtt_ms = inet ? rtt[1] + wob(64 + i, t, 4) : null;
      o.fails = 0;
      o.oks = Math.min(255, rounds);
      o.since_s = M.up - x.since;
      o.healthy_s = x.state === 'healthy' ? M.up - x.healthyAt : null;
      o.failback_in_s = k === M.best ? M.failbackIn : null;
      o.probes_sent = rounds * (M.probeOn ? 2 : 1);
      o.probes_ok = o.probes_sent;
      o.standby = k === 'wifi' && M.coldEff ? 'cold' : 'hot';
      o.reason = k === 'wifi' && x.state === 'down' ? wifiReason(c, w) : '';
      o.fault = 'none'; o.fault_left_s = 0; o.fault_set_s = 0; o.fault_drops = 0;   // test faults: serial console only
      o.overlap = x.overlap;
      return o;
    });
    if (M.multi) {   // allowed, but then both uplinks claim the same on-link subnet
      out.uplinks.forEach(function (o) {
        o.same_subnet = out.uplinks.some(function (p) {
          return p !== o && nz(o.ip) && nz(p.ip) && o.mask === p.mask && inNet(o.ip, p.ip, p.mask);
        });
      });
    }

    // Routing (all builds link the uplink wraps): the configured uplinks that started, the DNS
    // servers lwIP uses, what the wraps kept from leases (several uplinks)
    out.routing = { multi: M.multi, wraps: true, present: M.present.slice(), default_blocked: 0, default_foreign: 0,
                    dns_global: wan.dns.slice(), dns_foreign: 0,
                    dns_recorded: M.multi ? M.present.filter(function (k) { return M.ul[k].a.dhcp && M.ul[k].link; }).length : 0,
                    dns_blocked: 0, cb_fail: 0, eth_parked: false, eth_reparks: 0, dns_flushes: 0 };

    // Ethernet
    var eo = { mode: c.eth.mode, present: e.present, chip: e.present ? e.chip : '', link_detect: true, link: e.present };
    if (e.present) {
      var fsp = e.chip === 'w5500' ? (c.eth.speed || 0) : 0;   // eth.speed: forced 100 / 10 is half duplex
      eo.speed = fsp || 100;
      eo.full_duplex = !fsp;
      eo.mac = B.mac.eth;
      eo.ip = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : M.ul.eth.ip;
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
          wo.sta_ip = M.ul.wifi.ip;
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
      if (M.ul.halow) ho.link_check_fails = 0;
      ho.mac = B.mac.halow;
      ho.ip = h.lan ? norm(c.halow.lan.ip) : M.ul.halow ? M.ul.halow.ip : ZERO;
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
        // station-to-station relay (halow_relay.cpp): on unless halow.ap_isolate
        var rOn = !c.halow.ap_isolate, nSta = ho.clients.length;
        ho.relay = { on: rOn, isolate: !!c.halow.ap_isolate, stas: rOn ? nSta : 0,
                     ucast: rOn && nSta > 1 ? 1200 + M.up * 3 + t : 0, bcast: rOn && nSta ? 40 + Math.floor(M.up / 20) : 0,
                     tx_err: 0, drop_post: 0, drop_nomem: 0, drop_busy: 0, drop_off: 0, unknown_da: 0,
                     skipped: rOn && nSta ? 6 + Math.floor(M.up / 120) : 0 };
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
        ho.mesh = meshObj(c, M);
        var ms = ho.mesh.selected;
        if (ms) {   // the selection is the HaLow netif's gateway and its DNS (meshgwApplyGwT, meshgwDns)
          var g2 = meshBest(c, meshHeard(c, M).filter(function (g) { return g.ip !== ms; }), null);
          var d2 = g2 && meshTier(c, g2) >= 2 ? g2.ip : null;   // the second DNS: the next best usable gateway
          out.uplinks.forEach(function (o) {
            if (o.iface !== 'halow') return;
            o.gw = ms; o.dns1 = ms;
            if (d2) o.dns2 = d2;
          });
          if (out.wan.iface === 'halow') {
            out.wan.gw = ms; out.wan.dns1 = ms;
            if (d2) out.wan.dns2 = d2;
            out.routing.dns_global = [out.wan.dns1, out.wan.dns2];
          }
        }
      }
    }
    // the link watchdog while HaLow is an uplink (no stuck link in the simulated world)
    if (M.ul.halow) ho.wd = { fails: 0, reassoc_tried: false, reassocs: 0, stuck_s: 0, restarts: 0, gave_up: false, reboot_in_s: null, down_s: 0, down_reassocs: 0, down_restarts: 0 };
    if (h.sel) ho.base = baseObj(M, c, rtx);
    out.halow = ho;

    // USB network adapter (usbnetGetStatus)
    var uo = { mode: M.usb.lan ? 'lan' : M.usb.wan ? 'wan' : 'off', started: M.usb.started, mounted: M.usb.started, suspended: false,
               link: M.usb.link, lan_default: '192.168.' + HLR.usbDefaultThird(B.mac.sta) + '.1' };   // this unit's own subnet, whatever the mode
    if (M.usb.on) {
      if (!M.usb.paused) {   // the MACs are picked when USB networking starts
        uo.mac = B.mac.usb;
        uo.host_mac = M.usb.wan ? usbWanHostMac(B) : USB_HOST_MAC;
      }
      if (M.usb.lan) {
        uo.ip = norm(c.usb.lan.ip);
        uo.offer_gateway = c.usb.offer_gateway !== false;
      } else {   // the uplink's address as the netif has it (none while paused: no netif)
        var ux = M.ul.usb;
        uo.ip = ux.ip; uo.mask = ux.mask; uo.gw = ux.gw;
        uo.dhcp = !!c.wan.ifs.usb.dhcp;
        uo.wan_admin = c.usb.wan_admin !== false;
      }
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
               nat_active: !!(x.up && x.l.nat), isolate: !!x.l.isolate };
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
    out.lora = loraStatus(cfg, B, c, M, rtx);
    out.gps = gpsStatus(c, M, rtx);
    // display.cpp displayStatusJson: the T108 on an RC32 when it is turned on (one frame per refresh_s)
    var dsp = c.display || { enabled: false, pages: [] };
    if (!dsp.enabled) out.display = { enabled: false, state: 'off' };
    else if (B.name === 'xiao') out.display = { enabled: true, state: 'failed', error: 'invalid settings' };
    else {
      var dpn = Math.min(Math.max(rtx && rtx.dispPage || 1, 1), dsp.pages.length);
      out.display = { enabled: true, state: 'running', page: dpn, pages: dsp.pages.length, page_title: dsp.pages[dpn - 1].title,
                      frames: Math.max(0, Math.floor((M.up - 60) / (dsp.refresh_s || 5))), skipped_low_ram: 0, paused_low_ram: false,
                      last_flush_ms: 9.7 };
    }
    // ipfrag.cpp: IPv4 fragments reassembled before NAT
    // netstats.cpp: bytes and rates per interface kind, and CPU load per core
    var tr = {}, up = Math.max(1, M.up);
    [['halow', 24000, 61000], ['wifi', 9000, 15000], ['eth', 0, 0], ['usb', 0, 0], ['wan', 22000, 58000]].forEach(function (k) {
      var on = k[0] === 'eth' ? e.present : k[0] === 'usb' ? !!M.usb.link : true;
      var rx = on ? k[2] : 0, tx = on ? k[1] : 0;
      tr[k[0]] = { rx_bytes: rx * up, tx_bytes: tx * up, rx_bps: Math.round(rx * (1 + wob(3, M.t, 1) / 10)), tx_bps: Math.round(tx * (1 + wob(5, M.t, 1) / 10)) };
    });
    out.traffic = tr;
    out.cpu = { load: 9, cores: [12, 6], mhz: 240 };
    out.ipfrag = { active: true, max_bytes: 16384, fragments: 0, reassembled: 0, pending: 0, timeouts: 0, evicted: 0,
                   drop_oversize: 0, drop_nomem: 0, drop_bad: 0 };
    // udpnat.cpp: the NAT for UDP
    out.udpnat = { active: true, mappings: 14, max_mappings: 512, peers: 31, max_peers: 2048, idle_s: 300, out: 42 * up, in: 57 * up,
                   created: 14 + Math.floor(up / 20), port_changed: 0, refused: 0, expired: Math.floor(up / 20), evicted: 0,
                   drop_noport: 0, drop_source: 0, no_mem: 0 };
    // battery.cpp: the demo world's cell, slowly discharging from 3.95 V
    var bp = c.battery.pin, bv = Math.round((3.95 - (M.up % 7200) / 7200 * 0.1 + wob(7, M.t, 1) / 200) * 100) / 100;
    out.battery = bp < 0 ? { enabled: false, pin: bp, divider: c.battery.divider, ctrl_pin: c.battery.ctrl_pin, state: 'off', voltage: null, percent: null }
                         : { enabled: true, pin: bp, divider: c.battery.divider, ctrl_pin: c.battery.ctrl_pin, state: 'ok', voltage: bv,
                             percent: Math.round(68 + (bv - 3.9) / 0.1 * 11) };
    return out;
  };

  // ------------------------------------------------------------------ /api/clients

  function devJson(o) {
    return { mac: o.mac, ip: o.ip || '', iface: o.iface, host: o.host || '', rssi: o.rssi ? o.rssi : null,
             noise: o.noise ? o.noise : null, state: o.state === 2 ? 'authorized' : o.state === 1 ? 'associated' : null,
             aid: o.aid ? o.aid : null, unit: o.unit, kind: o.kind || 'client', dhcp: !!o.dhcp, active: true,
             last_seen_s: o.seen || 0, lease_s: o.lease == null ? null : o.lease, local: !!o.local,
             rtt_ms: o.rtt == null ? null : o.rtt, loss: o.loss == null ? null : o.loss };
  }

  // Link status (linkprobe): a unit's own readings of the link to its parent (up_*) and each unit's pings of its
  // devices (rtt_ms, loss over the last 8 pings, 100 = no reply: no time). dd60 is healthy; the XIAO is weak and
  // cycles through clean, lossy and no reply; wired devices answer in 1-2 ms, Wi-Fi ones in 3-8 ms
  function rttMs(seed, t, lo, hi) { return lo + (t * 7 + seed * 5) % (hi - lo + 1); }
  function xiaoLoss(t) { return t % 5 === 0 ? 100 : t % 3 === 0 ? 20 : 0; }
  function withUp(u, rssi, rtt, loss, age) {
    u.up_rssi = rssi; u.up_rtt_ms = loss >= 100 ? null : rtt; u.up_loss = loss; u.up_age_s = age;
    return u;
  }
  function devLink(d, seed, t) {
    if (d.mac === XIAO.mac) { var l = xiaoLoss(t); return { rtt: l >= 100 ? null : 30 + ((t + 4) % 8) * 4, loss: l }; }
    if (d.mac === REMOTE.mac || d.iface === 'halow') return { rtt: rttMs(seed, t, 4, 10), loss: 0 };
    return { rtt: d.iface === 'wifi' ? rttMs(seed, t, 3, 8) : rttMs(seed, t, 1, 2), loss: 0 };
  }
  function withLink(o, d, seed, t) { var k = devLink(d, seed, t); o.rtt = k.rtt; o.loss = k.loss; return o; }

  // a unit's details for the map (clients.cpp, 1.8.1): its enabled interfaces [iface, role, up], battery %, GPS, uptime
  function ownIfs(c, M) {
    var r = [], hm = c.halow.mode, wm = c.wifi.mode;
    if (hm !== 'off') r.push(['halow', { ap: 'ap', sta: 'sta', mesh_gw: 'gate', mesh_point: 'mesh' }[hm] || hm, hm === 'ap' || hm === 'mesh_gw' || M.wan.up]);
    if (wm && wm !== 'off') r.push(['wifi', wm, true]);
    if (c.eth.mode !== 'off') r.push(['eth', c.eth.mode, true]);
    if (c.usb && c.usb.mode !== 'off') r.push(['usb', c.usb.mode, !rt0.usbPaused]);
    return r;
  }
  var rt0 = {};
  function det(o, ifs, bat, gps, up) { o.ifs = ifs; o.battery = bat; o.gps = gps; o.uptime_s = up; return o; }

  HLR.clients = function (cfg, board, rt) {
    rt0 = rt || {};
    var M = model(cfg, board, rt), t = M.t, me = M.me, wan = M.wan;
    var units = [], devices = [];
    var upFresh = M.share && !!M.upBase && lc(M.upBase.name) !== lc(me);
    // no WAN netif: netWanMac() fails, the MAC is zeroed and macStr() prints ""
    var own = { name: me, ip: wan.up ? wan.ip : '', mac: wan.netif ? wan.mac : '',
                 parent: upFresh ? M.upBase.name : '', gw: wan.up ? wan.gw : '', fw: FW, self: true, age_s: 0 };
    // the top of the network sends no up_* (nothing above it but its gateway)
    if (upFresh) withUp(own, M.halow.net.linkRssi + wob(31, t, 2), rttMs(1, t, 4, 10), 0, t % 5);
    units.push(det(own, ownIfs(M.c, M), null, null, rt0.uptimeS != null ? rt0.uptimeS : t));

    M.devs.forEach(function (d) {
      devices.push(withLink({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi, noise: d.noise, state: d.state,
                              aid: d.aid, unit: me, dhcp: d.dhcp, seen: d.seenS, lease: d.leaseS, local: true }, d, d.seed, t));
    });

    // downstream: the remote unit's REPORT (it shares too; it needs an address on our HaLow LAN)
    if (M.share && M.remote && lc(me) !== REMOTE.name) {
      var age = 2 + (t % 9);
      units.push(det(withUp({ name: REMOTE.name, ip: M.remote.ip, mac: REMOTE.mac, parent: me, gw: norm(M.remote.gw), fw: FW,
                         self: false, age_s: age }, -61 + wob(42, t, 2), rttMs(2, t, 4, 10), 0, age + t % 5),
                     [['halow', 'sta', true], ['wifi', 'ap', true], ['eth', 'lan', true]], 87 - Math.floor(t / 600) % 40, { state: 'fix', sats: 9 }, 26460 + t));
      REMOTE.devices.forEach(function (d, i) {
        devices.push(withLink({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi ? d.rssi + wob(41, t, 2) : 0,
                                unit: REMOTE.name, dhcp: d.dhcp, seen: d.seen + age, lease: null, local: false }, d, 20 + i, t));
      });
    }
    var xd = null;
    M.devs.forEach(function (d) { if (d.mac === XIAO.mac && d.ip) xd = d; });
    if (M.share && xd) {   // the XIAO's REPORT
      var xage = 1 + (t % 6);
      units.push(det(withUp({ name: XIAO.name, ip: xd.ip, mac: XIAO.mac, parent: me, gw: norm(M.c.halow.lan.ip), fw: FW,
                         self: false, age_s: xage }, -82 + wob(43, t, 2), 30 + (t % 8) * 4, xiaoLoss(t), xage + t % 5),
                     [['halow', 'sta', true], ['usb', 'lan', true]], 18, { state: 'no fix', sats: 2 }, 540 + t));
      XIAO.devices.forEach(function (d, i) {
        devices.push(withLink({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, unit: XIAO.name, dhcp: d.dhcp,
                                seen: d.seen + xage, lease: null, local: false }, d, 30 + i, t));
      });
    }

    // upstream: the base's NETWORK list = its whole merged view minus what this unit reported
    // (sendMerged skip): the base, its own devices, its HaLow stations (this unit and, on the
    // ddc4 base, the sample remote unit dd60) and dd60's subtree
    if (upFresh) {
      var b = M.upBase, bage = 1 + (t % 7);
      var dd60 = b.hasDd60 && lc(me) !== REMOTE.name, dage = bage + 2 + (t % 9);
      units.push(det({ name: b.name, ip: HOME.ip, mac: b.wanMac, parent: '', gw: HOME.gw, fw: FW, self: false, age_s: bage },
                     [['halow', 'ap', true], ['wifi', 'ap', true], ['eth', 'wan', true]], null, null, 190800 + t));
      if (dd60) {
        units.push(det(withUp({ name: REMOTE.name, ip: DD60_ON_BASE, mac: REMOTE.mac, parent: b.name, gw: BASE_LAN.ip, fw: FW,
                           self: false, age_s: dage }, -61 + wob(42, t, 2), rttMs(2, t, 4, 10), 0, dage + t % 5),
                       [['halow', 'sta', true], ['wifi', 'ap', true], ['eth', 'lan', true]], 87 - Math.floor(t / 600) % 40, { state: 'fix', sats: 9 }, 26460 + t));
        devices.push(withLink({ mac: REMOTE.mac, ip: DD60_ON_BASE, iface: 'halow', host: REMOTE.name, rssi: REMOTE.rssi + wob(53, t, 2),
                                unit: b.name, dhcp: true, seen: 1 + bage, lease: null, local: false }, REMOTE, 40, t));
      }
      BASE_DEVICES.forEach(function (d, i) {
        devices.push(withLink({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi + wob(51, t, 2), unit: b.name,
                                dhcp: d.dhcp, seen: d.seen + bage, lease: null, local: false }, d, 41 + i, t));
      });
      devices.push(withLink({ mac: M.B.mac.halow, ip: wan.ip, iface: 'halow', host: me, rssi: -58 + wob(52, t, 2), unit: b.name,
                              dhcp: !!M.c.wan.ifs.halow.dhcp, seen: 1 + bage, lease: null, local: false }, { iface: 'halow' }, 45, t));
      if (dd60) {
        REMOTE.devices.forEach(function (d, i) {
          devices.push(withLink({ mac: d.mac, ip: d.ip, iface: d.iface, host: d.host, rssi: d.rssi ? d.rssi + wob(41, t, 2) : 0,
                                  unit: REMOTE.name, dhcp: d.dhcp, seen: d.seen + dage, lease: null, local: false }, d, 20 + i, t));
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
    return { results: halowRows(M, M.B.morse) };
  };
  function halowRows(M, morse) {   // the networks in range; morse: the Morse backend's keys
    return M.hnets.filter(function (n) { return has(n.regions, M.c.halow.region); }).map(function (n) {
      var o = { ssid: n.ssid, bssid: n.bssid, rssi: n.rssi + rnd(-2, 2), noise: n.noise + rnd(-1, 1), channel: n.channel };
      if (morse) { o.bw = n.bw; o.freq_khz = n.freq; }
      o.security = n.sec;
      return o;
    });
  }

  // The background scan of a HaLow client: about 6 s, started with start, then polled. scan: the latest
  // one ({gen, atMs}, demo.js keeps it), nowMs: the clock. Returns {status, body, scan}.
  var SCAN_MS = 6000;
  HLR.scanHalowAsync = function (cfg, board, rt, scan, start, nowMs) {
    var M = model(cfg, board, rt || {}), h = M.halow, sc = scan && scan.gen ? scan : { gen: 0, atMs: 0 };
    function r(status, body) { return { status: status, body: body, scan: sc }; }
    if (start) {
      if (!h.started) return r(200, { state: 'failed', results: [], error: 'HaLow is not running' });
      if (!h.isSta) return r(200, { state: 'failed', results: [], error: 'the background HaLow scan works in client (STA) mode only' });
      if (h.sel && (h.sel.state === 'pinned_wait' || h.sel.state === 'assoc_wait'))
        return r(409, { ok: false, error: 'a BASE move is in progress, try again' });
      if (!(sc.gen && nowMs - sc.atMs < SCAN_MS)) sc = { gen: sc.gen + 1, atMs: nowMs };
      return r(200, { state: 'running', gen: sc.gen });
    }
    if (!sc.gen) return r(200, { state: 'idle', owner: 'none', gen: 0, directed: false, age_s: null, results: [] });
    var age = nowMs - sc.atMs, run = age < SCAN_MS;
    return r(200, { state: run ? 'running' : 'ok', owner: 'web', gen: sc.gen, directed: false,
                    age_s: Math.floor((run ? age : age - SCAN_MS) / 1000), results: run ? [] : halowRows(M, true) });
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

  HLR.ping = function (host, cfg, board, count, rt) {   // rt: the running unit's, for the uplink in use
    var M = model(cfg, board, rt || { uptimeS: 3600 }), wan = M.wan;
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
    var wanLat = { eth: [1, 3], wifi: [3, 9], halow: [11, 24], usb: [1, 3], none: [1, 3] }[wan.iface];
    var netLat = { eth: [18, 31], wifi: [24, 48], halow: [42, 85], usb: [30, 62], none: [18, 31] }[wan.iface];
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
    log('net: uplinks=' + (M.order.length ? M.order.join('>') : 'none') + ' eth=' + c.eth.mode + ' wifi=' + c.wifi.mode +
        ' halow=' + c.halow.mode + ' usb=' + (M.usb.lan ? 'lan' : M.usb.wan ? 'wan' : 'off'));
    function dhcpWord(k) { return c.wan.ifs[k].dhcp ? 'DHCP' : 'static'; }   // the uplink's own addressing
    // wifiBegin parks a cold standby behind another uplink by the configuration (uplinksWifiWantedAtBoot)
    var coldAtBoot = w.sta && c.wan.wifi_standby === 'cold' && M.order.length >= 2 && M.order[0] !== 'wifi';
    var txp = Number(c.halow.tx_power_dbm) || 0;
    if (B.morse) {
      log('rng: SAR-ADC entropy source on (' + (!B.wifi || c.wifi.mode === 'off' ? '2.4 GHz radio off' : 'until Wi-Fi starts') + ')');
      if (h.on) {
        log('halow: morse ' + MORSE.lib + ' fw ' + MORSE.fw + ' chip ' + MORSE.chip + ", BCF '" + MORSE.bcfDesc + "' " + MORSE.bcfVer + ', power save off');
        if (txp) log('halow: max TX power ' + txp + ' dBm (ok)');
        log("halow: STA '" + c.halow.ssid + "' region " + c.halow.region + ' (' + dhcpWord('halow') + '), Morse backend running');
      }
    } else if (h.on) {
      if (txp) log('halow: max TX power ' + txp + ' dBm (ok)');
      var ok = h.started ? 'ok' : 'FAILED';
      if (h.mode === 'ap') {
        log("halow: AP '" + c.halow.ssid + "' region " + c.halow.region + ' ch ' + c.halow.channel + ' bw ' + c.halow.bw + ' MHz -> ' + ok);
      } else if (h.mode === 'sta') {
        log("halow: STA connecting to '" + c.halow.ssid + "' region " + c.halow.region + ' (' + dhcpWord('halow') + '), scan back-off <= 30 s');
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
      if (coldAtBoot) {
        log('wifi: cold standby, client connects only when needed');
      } else if (w.sta) {
        log("wifi: connecting to '" + c.wifi.sta_ssid + "' (" + dhcpWord('wifi') + ')');
      }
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
        else if (!c.wan.ifs.eth.dhcp) log('eth: WAN static ' + norm(c.wan.ifs.eth.ip) + ' gw ' + norm(c.wan.ifs.eth.gw));
        else log('eth: WAN DHCP client');
      }
    }
    // uplinksDecide(): which uplinks started
    if (M.multi) {
      var fb = Number(c.wan.failback_s) || 0;
      log('net: uplinks=' + M.present.join('>') + ' (' + M.present.length + ' present, internet probe ' + (M.probeOn ? 'on' : 'off') +
          ', failback ' + (fb ? fb + ' s' : 'off') +
          (!has(M.present, 'wifi') || M.present[0] === 'wifi' ? '' : M.coldEff ? ', Wi-Fi backup cold' : ', Wi-Fi backup hot') + ')');
    }
    if (coldAtBoot && !M.coldEff) log('wifi: client unparked, connecting');   // no uplink ahead of it started
    if (M.order.length >= 2) {
      M.order.forEach(function (k) {
        if (!M.ul[k].present) log('uplinks: ' + UL_LABEL[k] + ' is set as an uplink but its interface did not start; ' +
                                  (M.present.length === 1 ? 'running on ' + M.present[0] + ' only' : 'ignored'));
      });
    }
    if (!M.multi) log('net: WAN=' + M.active);
    if (M.usb.paused === 'maintenance') {
      log('usb: maintenance boot: USB networking paused until the next reset; console and flashing on USB-Serial/JTAG');
    } else if (M.usb.paused) {
      log('usb: the last 3 reset(s) were crashes');
      log('usb: safe mode: 3 crashes in a row, USB networking paused until the next reset; console on USB-Serial/JTAG');
    } else if (M.usb.wan) {
      var ua = c.wan.ifs.usb;
      log('usb: uplink' + (ua.dhcp ? ', DHCP client' : ' ' + norm(ua.ip) + '/' + norm(ua.mask) + ' gw ' + norm(ua.gw)) +
          ', router MAC ' + B.mac.usb + ', host MAC ' + usbWanHostMac(B));
      log('usb: switching the USB port to OTG; console continues on the new USB serial port');
      log('usb: OTG device started (' + USB_VIDPID + '), console moved to the new USB serial port');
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
    if (M.usb.link && M.usb.wan) {
      log('usb: host connected, link up');
      var uu = M.ul.usb;
      if (nz(uu.ip)) log('usb: uplink got ' + uu.ip + ' gw ' + uu.gw);
    } else if (M.usb.link) {
      log('usb: host connected, link up');
      var ul = c.usb.lan;
      if (ul.dhcp) log('usb: DHCP server ' + norm(ul.dhcp_start) + ' - ' + norm(ul.dhcp_end) + (c.usb.offer_gateway === false ? ' (no gateway offered)' : ''));
      natLine('usb');
    }
    if (e.present) {
      var fsl = e.chip === 'w5500' ? (c.eth.speed || 0) : 0;
      if (fsl) log('eth: link forced to ' + fsl + ' Mbps half duplex (autonegotiation off)');
      log('eth: link up ' + (fsl || 100) + ' Mbps ' + (fsl ? 'half' : 'full'));
      var gotIp = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : M.ul.eth.addr[0];
      var gotGw = c.eth.mode === 'lan' ? norm(c.eth.lan.ip) : M.ul.eth.addr[2];
      log('eth: got IP ' + gotIp + ' gw ' + gotGw);
      if (c.eth.mode === 'lan') {
        if (c.eth.lan.dhcp) log('eth: DHCP server ' + norm(c.eth.lan.dhcp_start) + ' - ' + norm(c.eth.lan.dhcp_end));
        natLine('eth');
      }
    }
    // a cold standby never connects while another uplink works; with none it does once the
    // start-up time is over
    if (w.sta && M.ul.wifi.parkedUntil !== Infinity) {
      var wu = M.ul.wifi;
      if (wu.parkedUntil) log('wifi: client unparked, connecting');
      if (wu.net) {
        log("wifi: connected to '" + c.wifi.sta_ssid + "'");
        log('wifi: got IP ' + wu.addr[0] + ' gw ' + wu.addr[2]);
      } else {
        log('wifi: disconnected (reason ' + w.reason + '), retrying with backoff');
      }
    }
    // the engine: leases inside a LAN's subnet are refused, and a first uplink that is not usable
    // hands over
    if (M.multi) {
      M.order.forEach(function (k) {
        var x = M.ul[k];
        if (!x.overlap) return;
        var m = ipToInt(x.addr[1]), bits = 0;
        for (var b = m; b; b = (b & (b - 1)) >>> 0) bits++;
        log('uplink: ' + k + ' refused: its subnet ' + intToIp(ipToInt(x.addr[0]) & m) + '/' + bits + ' overlaps the ' + x.overlap);
        if (k === 'wifi') {
          log('wifi: client parked (subnet overlaps a LAN)');
          log('wifi: disconnected (reason 8)');   // ASSOC_LEAVE, no retry while parked
        }
      });
      if (M.bootSwitch) log('wan: switched ' + M.bootSwitch.from + ' -> ' + M.bootSwitch.to + ' (' + M.bootSwitch.reason + ')');
    }
    if (M.wdUsbPaused && Number(c.sys.wan_watchdog_min) > 0) log('wan: watchdog paused: the only uplink is USB');
    if (wan.up) {
      log('wan: up (' + wan.ip + ')');
      if (c.sys.ntp) log('ntp: syncing with ' + c.sys.ntp);
    }
    if (!B.morse && h.started && h.lan && c.halow.lan.dhcp) {
      log('halow: DHCP server ' + norm(c.halow.lan.dhcp_start) + ' - ' + norm(c.halow.lan.dhcp_end));
    }
    if (c.sys.dns_proxy === false && wan.up) {
      var aw = c.wan.ifs[M.active];
      var before = nz(c.sys.dns1) ? norm(c.sys.dns1) : (!aw.dhcp && nz(aw.dns1) ? norm(aw.dns1) : '1.1.1.1');
      if (!w.ap || wan.dns[0] !== before) log('dns: LAN clients now get ' + wan.dns[0]);
    }
    if (c.sys.mdns !== false) log('mdns: http://' + c.sys.hostname + '.local/');
    // LoRa starts 3 s after the boot (loraBegin), once the network is up
    var LM = loraModel(cfg, B, c), lf = LM.rf, lmhz = (lf.freqKhz / 1000).toFixed(3);
    if (LM.state === 'error') {
      log('lora: version read gave FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF FF (BUSY GPIO40 low, MISO idle HIGH with pull-down)');
      log('lora: ' + LM.err);
    } else if (LM.state === 'ready') {
      if (LM.overlap)
        log('lora: warning: ' + lmhz + ' MHz is inside the HaLow channel: both radios will suffer');
      if (lf.mode === 'meshcore')
        log('lora: ' + LM.chip + ' ready, MeshCore repeater on ' + lmhz + ' MHz SF' + lf.sf + ' BW' + khz(lf.bwHz) + ' CR4/' + lf.cr + ' ' +
            lf.dbm + ' dBm' + (lf.preset ? ', preset ' + lf.preset : ''));
      else if (lf.mode === 'link' && lf.flrc)
        log('lora: ' + LM.chip + ' ready, FLRC link on ' + lmhz + ' MHz ' + lf.flrcKbps + ' kbps ' + lf.dbm + ' dBm, node ' + LM.node + ', ' +
            (LM.l.link.key ? 'own' : 'HaLow-derived') + ' key');
      else if (lf.mode === 'link')
        log('lora: ' + LM.chip + ' ready, LoRa link on ' + lmhz + ' MHz SF' + lf.sf + ' BW' + Math.floor(lf.bwHz / 1000) + ' CR4/' + lf.cr + ' ' +
            lf.dbm + ' dBm, node ' + LM.node + ', ' + (LM.l.link.key ? 'own' : 'HaLow-derived') + ' key');
      else
        log('lora: ' + LM.chip + ' ready, ' + lmhz + ' MHz SF' + lf.sf + ' BW' + Math.floor(lf.bwHz / 1000) + ' CR4/' + lf.cr + ' ' + lf.dbm +
            ' dBm, node ' + LM.node);
    }
    return L;
  };

  // ------------------------------------------------------------------ POST /api/uplink/use

  // The web route checks the name, then uplinksUse() pins the uplink until the next restart, or
  // "auto" leaves the choice to the engine again; it acts on its next pass (selectActive). Returns
  // {ok:false, status, error}, or {ok:true, active, pin, hold, holdUntilS, then, sw, log}: the new
  // rt.pin / rt.hold / rt.holdUntilS, the switch made now (sw) or once the hold ends (then), and
  // the log lines.
  HLR.uplinkUse = function (cfg, board, rt, iface) {
    rt = rt || {};
    var M = model(cfg, board, rt), name = String(iface == null ? '' : iface), k = lc(name);
    function no(status, error) { return { ok: false, status: status, error: error }; }
    if (k !== 'auto' && !has(UL_ORDER, k)) return no(400, "unknown interface '" + name + "' (eth, halow, wifi, usb or auto)");
    if (M.B.morse) return no(409, 'not available on this firmware (one uplink only)');
    if (!M.multi) return no(409, M.order.length >= 2 ? 'only one of the configured uplinks started' : 'only one uplink is configured');
    var x = k === 'auto' ? null : M.ul[k];
    if (k !== 'auto' && !x) return no(409, k + ' is not a configured uplink');
    if (x && x.tier < 2) return no(409, k + ' is not usable now (state ' + x.state + ')');
    var pin = x ? k : '', cur = M.active;
    var r = { ok: true, active: pin || cur, pin: pin, hold: '', holdUntilS: null, then: null, sw: null, log: [] };
    if (pin !== M.pin) r.log.push(pin ? 'uplink: manual choice ' + pin : 'uplink: back to automatic selection');
    if (pin) {
      if (pin !== cur) r.sw = { from: cur, to: pin, reason: 'manual', at_s: M.up };
      return r;
    }
    // automatic again, from the uplink in use: at once to a better one; back to an earlier healthy
    // one after the failback hold (none during the start, never with wan.failback_s 0); automatic
    // switches at least ANTIFLAP_S apart
    var b = M.best, bx = M.ul[b];
    if (b === cur) return r;
    var last = lastSwitch(M, rt), at = Math.max(M.up, last ? last.at_s + ANTIFLAP_S : 0), why;
    if (M.ul[cur].tier < bx.tier) {
      why = switchReason(M, cur, b);
    } else if (bx.tier === 3) {
      var fb = Number(M.c.wan.failback_s) || 0;
      if (at >= BOOT_FAILBACK_S) at = fb ? Math.max(at, bx.healthyAt + fb) : null;
      if (at != null) why = 'failback: ' + b + ' healthy for ' + (at - bx.healthyAt) + ' s';
    } else {
      why = b + ' is ahead in wan.order';
    }
    var sw = at == null ? null : { from: cur, to: b, reason: why, at_s: at };
    if (sw && at <= M.up) {
      r.sw = sw;
    } else {
      r.hold = cur;
      r.holdUntilS = at;
      r.then = sw;
    }
    return r;
  };

  // ------------------------------------------------------------------ POST /api/mesh/use

  // meshgwUse(): gw = 1-4 (a gateway that is usable now, until "auto" or a restart) or auto. Returns
  // {ok:false, status, error}, or {ok:true, msg, pin, sw, log}: the new rt.meshPin, the switch made
  // now (from, to, reason, at_s; null for none) and the log lines.
  HLR.meshUse = function (cfg, board, rt, arg) {
    rt = rt || {};
    var M = model(cfg, board, rt), c = M.c, h = c.halow, a = lc(String(arg == null ? '' : arg).trim());
    function no(status, error) { return { ok: false, status: status, error: error }; }
    if (a !== 'auto' && !/^[1-4]$/.test(a)) return no(400, 'gw must be 1-4 or auto');
    if (M.B.morse) return no(409, 'not available on this firmware (no mesh)');
    if (h.mode !== 'mesh_point' || String(h.mesh_select) === 'off') return no(409, 'this unit is not a mesh point with gateway selection');
    var gws = meshHeard(c, M), pin = Number(rt.meshPin) || 0, cur = meshSel(c, gws, pin), k = a === 'auto' ? 0 : Number(a), g = null;
    if (k) {
      gws.forEach(function (x) { if (x.id === k) g = x; });
      if (!g) return no(409, 'unknown gateway ' + k);
      var t = meshTier(c, g);
      if (t < 2) return no(409, 'gateway ' + k + ' is not usable now (' + (t === 0 ? 'not heard' : 'no internet') + ')');
    }
    var to = k ? g : meshBest(c, gws, null);
    var r = { ok: true, pin: k, sw: null, log: [],
              msg: k ? 'using gateway ' + k + ' (' + g.ip + ') until auto or a restart' : 'automatic gateway choice' };
    if (k !== pin) r.log.push(k ? 'mesh: manual choice gateway ' + k : 'mesh: automatic gateway choice');
    if (to && to !== cur && (!cur || to.id !== cur.id)) {
      r.sw = { from: cur ? cur.ip : '', to: to.ip, reason: k ? 'manual choice of gw' + k : 'priority: gw' + to.id + ' preferred', at_s: M.up };
      r.log.push('mesh: gateway ' + r.sw.from + ' -> ' + to.ip + ' (' + r.sw.reason + ')');
    }
    return r;
  };

  // ------------------------------------------------------------------ POST /api/halow/switch

  // baseSelSwitch(): to = 1-4, a BSSID, next or auto. Returns {ok:false, status, error}, or {ok:true,
  // reply, manual, log} plus, for a move, {pin, moveAt, bl, move}: the new rt.basePin / rt.baseMoveAt /
  // rt.baseBl and the last_move record.
  HLR.halowSwitch = function (cfg, board, rt, to) {
    rt = rt || {};
    var M = model(cfg, board, rt), c = M.c, s = M.halow.sel, t = String(to == null ? '' : to).trim(), k = lc(t), up = M.up;
    function no(status, error) { return { ok: false, status: status, error: error }; }
    var mac = /^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$/.test(t) && !(parseInt(t, 16) & 1) && /[1-9A-Fa-f]/.test(t);
    if (!/^[1-4]$/.test(t) && !mac && k !== 'next' && k !== 'auto') return no(400, 'to must be 1-4, a BSSID, next or auto');
    var lb = (c.halow.bases || []).map(function (x) { return String(x || '').toUpperCase(); });
    if (!(M.halow.isSta || c.halow.mode === 'sta') || !lb.some(Boolean)) return no(409, 'no BASEs are listed (halow.bases)');
    if (k === 'auto') return { ok: true, reply: { ok: true, manual: false }, manual: false,
                               log: rt.baseManual ? ['halow: BASE selection automatic again'] : [] };
    if (!s) return no(409, 'HaLow is not running');
    if (s.state === 'pinned_wait' || s.state === 'assoc_wait') return no(409, 'a BASE move is in progress, try again in ' + Math.max(1, s.busy) + ' s');
    var dst, cur = s.assoc || s.pin;
    if (/^[1-4]$/.test(t)) {
      dst = lb[Number(t) - 1];
      if (!dst) return no(409, 'BASE ' + t + ' is empty');
    } else if (mac) {
      dst = t.toUpperCase();
      if (!has(lb, dst) && c.halow.bases_only) return no(409, dst + ' is not a listed BASE (listed BASEs only is on)');
      if (!has(lb, dst) && !s.air[dst]) return no(409, dst + ' has not been seen recently; scan first');
    } else {
      var nx = lb.filter(function (b) { return b && s.air[b]; }).concat(c.halow.bases_only ? [] : Object.keys(s.air), lb)
        .filter(function (b) { return b && b !== cur && !s.bl[b]; });
      if (!nx.length) return no(409, 'no other BASE is available');
      dst = nx[0];
    }
    if (k !== 'next' && dst === s.pin && s.state === 'on_base') return { ok: true, reply: { ok: true, state: 'on_base', note: 'already on this BASE' }, manual: s.manual, log: [] };
    var bl = {};
    Object.keys(s.bl).forEach(function (b) { if (b !== dst) bl[b] = s.bl[b]; });
    if (k === 'next') bl[cur] = { until: up + BS_K.bl_short_s, why: 'manual' };
    var li = lb.indexOf(dst), name = li >= 0 ? String((c.halow.base_names || [])[li] || '') : '';
    return { ok: true, reply: { ok: true, state: 'pinned_wait', pin: dst, name: name, manual: true }, manual: true,
             pin: dst, moveAt: up, bl: bl,
             move: { from: cur, to: dst, why: 'manual', reason: 'moved by hand', at_s: up, fail_at_s: null, detect_ms: 0,
                     scans: 0, scan_ms: 0, apply_ms: 180, assoc_ms: MOVE_PIN_S * 1000, took_ms: (MOVE_PIN_S + MOVE_ASSOC_S) * 1000 },
             log: ['halow: moving to ' + (li >= 0 ? 'BASE ' + (li + 1) + ' ' + name : 'BSSID') + ' ' + dst + ' (by hand)'] };
  };

  // for tests / other demo files
  HLR._statusModel = model;
})();
