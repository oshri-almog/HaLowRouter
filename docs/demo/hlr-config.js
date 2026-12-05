/*
 * HaLowRouter web UI demo: configuration model.
 *
 * This is a port of firmware/HaLowRouter/config.cpp (firmware 1.3.0) to browser JavaScript, so the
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
 *   sampleConfig(board)          the demo's starting config (tools/mock_server.py sample world)
 *   publicConfig(cfg)            GET /api/config            (admin password blanked)
 *   exportConfig(cfg)            GET /api/config?export=1   (everything)
 *   applyConfig(cfg, body, board, backend)  POST /api/config -> {ok:true, cfg} | {ok:false, status:400, error}
 *   configWarning(cfg, board, backend)      sys.config_warning a unit would show booting this config ('' if valid)
 *   loadSavedConfig(text, board, backend)   configLoad(): {cfg, warning} for a saved JSON text (repairs it)
 *   wanIf(cfg)                   the configured primary uplink: 'eth' | 'wifi' | 'halow' | 'none' (configWanIf)
 *   uplinks(cfg)                 the configured uplinks in wan.order (configUplinks)
 *   halowBases(cfg)              how many BSSIDs halow.bases lists (configHalowBases)
 *   halowDefaultCreds(cfg)       the HaLow SSID or password is the factory one (configHalowDefaultCreds)
 *   baseWdMinMinutes(cfg)        the shortest WAN watchdog other than off with BASEs listed (configBaseWdMinMinutes)
 * board is 'rc32' (all features) or 'xiao' (HaLow off/sta, US/CA/AU, no 2.4 GHz Wi-Fi, no Ethernet,
 * USB LAN). backend is the HaLow backend: 'heltec' (default; up to 3 uplinks) or 'morse' (HaLow off/sta,
 * one uplink); the XIAO always runs 'morse'.
 */
(function () {
  'use strict';
  var HLR = window.HLR = window.HLR || {};

  var MAX_PORT_FORWARDS = 16;
  var HLR_BASES = 4;   // BASEs a HaLow client can list (halow.bases)
  var HALOW_DEFAULT_SSID = 'HaLowRouter', HALOW_DEFAULT_PASS = 'halowrouter';   // the factory HaLow network
  var WIFI_MAX_CHANNEL = 11;   // no Wi-Fi country set: the driver's world-safe default allows 1-11
  var MAC_SUFFIX = { rc32: 'DDC4', xiao: '5E10' };   // sample MAC suffixes (hostname / AP SSID)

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
  function maxUplinks(backend) { return backend === 'morse' ? 1 : 3; }   // configMaxUplinks
  var XIAO_REGIONS = ['US', 'CA', 'AU'];
  function regionAllowed(board, r) { return board !== 'xiao' || XIAO_REGIONS.indexOf(r) >= 0; }
  function boardHasWifi(board) { return board !== 'xiao'; }
  function boardHasEth(board) { return board !== 'xiao'; }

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

  // ---- uplinks (configIsUplink / configUplinks / configWanIf / configInetProbeOn) ----

  var UL_ORDER = ['eth', 'halow', 'wifi'];   // the default wan.order
  var UL_LABEL = { eth: 'Ethernet', wifi: 'Wi-Fi client', halow: 'HaLow client' };   // wanIfLabel
  var UL_KEYS = ['dhcp', 'ip', 'mask', 'gw', 'dns1', 'dns2'];   // one uplink's addressing (UlAddr)
  function wanIfFrom(s) { var l = asciiLower(s); return Object.prototype.hasOwnProperty.call(UL_LABEL, l) ? l : null; }
  function isUplink(c, w) {
    if (w === 'eth') return !!c.eth && c.eth.mode === 'wan';
    if (w === 'wifi') return !!c.wifi && (c.wifi.mode === 'sta' || c.wifi.mode === 'apsta');
    if (w === 'halow') return !!c.halow && (c.halow.mode === 'sta' || c.halow.mode === 'mesh_point');
    return false;
  }
  function uplinksOf(c) {
    if (!c) return [];
    var order = c.wan && Array.isArray(c.wan.order) ? c.wan.order : UL_ORDER;
    return order.filter(function (w) { return isUplink(c, w); });
  }
  function primaryOf(c) { return uplinksOf(c)[0] || 'none'; }
  function inetProbeOn(c) {
    var p = c.wan.inet_probe;
    return p === 'on' ? true : p === 'off' ? false : uplinksOf(c).length >= 2;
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
             dhcp_end: '192.168.' + third + '.199', lease_min: 120, nat: true };
  }

  // WAN: the legacy mirror of the primary uplink, and the template of every uplink
  function wanDefaults() {
    function t() { return { dhcp: true, ip: '192.168.1.2', mask: '255.255.255.0', gw: '192.168.1.1', dns1: '1.1.1.1', dns2: '8.8.8.8' }; }
    var w = t();
    w.order = UL_ORDER.slice();
    w.ifs = { eth: t(), wifi: t(), halow: t() };
    w.inet_probe = 'auto'; w.probe = ['1.1.1.1', '8.8.8.8']; w.probe_s = 5; w.fail_n = 3; w.ok_n = 3;
    w.failback_s = 60; w.wifi_standby = 'hot';
    return w;
  }

  function defaults(board, backend) {
    board = boardOf(board);
    var suffix = MAC_SUFFIX[board];
    var c = {
      sys: { hostname: ('halow-router-' + suffix).toLowerCase(), admin_user: 'admin', admin_pass: 'admin',
             ntp: 'pool.ntp.org', tz: 'UTC0', remote_admin: false, dns_proxy: true, dns1: '0.0.0.0', dns2: '0.0.0.0',
             wan_watchdog_min: 0, mdns: true, share_clients: true },
      wan: wanDefaults(),
      eth: { mode: 'wan', chip: 'auto', lan: lanDefaults(110),
             pins: { cs: 42, sck: 41, mosi: 40, miso: 38, rst: 39, 'int': 4 }, spi_mhz: 20 },
      wifi: { mode: 'ap', ap_ssid: 'HaLowRouter-' + suffix, ap_pass: 'halowsetup', ap_channel: 6, ap_hidden: false,
              ap_max_clients: 8, lan: lanDefaults(4), sta_ssid: '', sta_pass: '', tx_power_qdbm: 0 },
      halow: { mode: 'ap', region: 'US', ssid: HALOW_DEFAULT_SSID, pass: HALOW_DEFAULT_PASS, channel: 28, bw: 8, max_stas: 8,
               tx_power_dbm: 0, beacon_tu: 0, dtim: 0, lan: lanDefaults(150), mesh_peers: ['', '', '', ''],
               // no BASEs listed: the BASE selector stays off (the same on every board and backend)
               bases: ['', '', '', ''], base_names: ['', '', '', ''], bases_only: false, failback: false, fail_s: 40 },
      usb: { mode: 'off', offer_gateway: true, lan: lanDefaults(170) },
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
      c.sys.hostname = ('halow-xiao-' + suffix).toLowerCase();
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
  function sampleConfig(board) {
    board = boardOf(board);
    var c = defaults(board);
    if (board === 'rc32') {
      c.port_forwards = [
        { enabled: true, name: 'remote-web', proto: 'tcp', ext_port: 8081, ip: '192.168.150.100', port: 80 },
        { enabled: true, name: 'camera', proto: 'tcp', ext_port: 8554, ip: '192.168.150.100', port: 554 },
        { enabled: false, name: 'sensor-udp', proto: 'udp', ext_port: 5683, ip: '192.168.4.120', port: 5683 }
      ];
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
  function canon(cfg, board) { var d = defaults(board); return fill(migrateWan(cfg ? dup(cfg) : null, d), d); }

  // ---- serialization (configToJson) ----

  function addrToJson(a) {
    return { dhcp: !!a.dhcp, ip: ipNorm(a.ip), mask: ipNorm(a.mask), gw: ipNorm(a.gw), dns1: ipNorm(a.dns1), dns2: ipNorm(a.dns2) };
  }
  // the legacy keys keep addressing the primary uplink, for older tools and firmware
  function wanToJson(c) {
    var w = c.wan, p = primaryOf(c), o = addrToJson(p !== 'none' ? w.ifs[p] : w);
    o.order = w.order.slice();
    o.ifs = { eth: addrToJson(w.ifs.eth), wifi: addrToJson(w.ifs.wifi), halow: addrToJson(w.ifs.halow) };
    o.inet_probe = w.inet_probe;
    o.probe = [ipNorm(w.probe[0]), ipNorm(w.probe[1])];
    o.probe_s = w.probe_s; o.fail_n = w.fail_n; o.ok_n = w.ok_n; o.failback_s = w.failback_s;
    o.wifi_standby = w.wifi_standby;
    return o;
  }

  function lanToJson(l) {
    return { ip: ipNorm(l.ip), mask: ipNorm(l.mask), dhcp: !!l.dhcp, dhcp_start: ipNorm(l.dhcp_start),
             dhcp_end: ipNorm(l.dhcp_end), lease_min: l.lease_min, nat: !!l.nat };
  }

  function toJson(cin, includeSecrets) {
    var c = canon(cin, looksXiao(cin) ? 'xiao' : 'rc32');
    var s = c.sys, e = c.eth, f = c.wifi, h = c.halow, u = c.usb;
    var peers = [], bases = [], names = [];
    for (var i = 0; i < 4; i++) peers.push(h.mesh_peers && typeof h.mesh_peers[i] === 'string' ? h.mesh_peers[i] : '');
    for (i = 0; i < HLR_BASES; i++) {
      bases.push(bssidStr(h.bases && h.bases[i]));
      names.push(h.base_names && typeof h.base_names[i] === 'string' ? h.base_names[i] : '');
    }
    return {
      sys: { hostname: s.hostname, admin_user: s.admin_user, admin_pass: includeSecrets ? s.admin_pass : '', ntp: s.ntp,
             tz: s.tz, remote_admin: !!s.remote_admin, dns_proxy: !!s.dns_proxy, dns1: ipNorm(s.dns1), dns2: ipNorm(s.dns2),
             wan_watchdog_min: s.wan_watchdog_min, mdns: !!s.mdns, share_clients: !!s.share_clients },
      wan: wanToJson(c),
      eth: { mode: e.mode, chip: e.chip, lan: lanToJson(e.lan),
             pins: { cs: e.pins.cs, sck: e.pins.sck, mosi: e.pins.mosi, miso: e.pins.miso, rst: e.pins.rst, 'int': e.pins['int'] },
             spi_mhz: e.spi_mhz },
      wifi: { mode: f.mode, ap_ssid: f.ap_ssid, ap_pass: f.ap_pass, ap_channel: f.ap_channel, ap_hidden: !!f.ap_hidden,
              ap_max_clients: f.ap_max_clients, lan: lanToJson(f.lan), sta_ssid: f.sta_ssid, sta_pass: f.sta_pass,
              tx_power_qdbm: f.tx_power_qdbm },
      halow: { mode: h.mode, region: h.region, ssid: h.ssid, pass: h.pass, channel: h.channel, bw: h.bw,
               max_stas: h.max_stas, tx_power_dbm: h.tx_power_dbm, beacon_tu: h.beacon_tu, dtim: h.dtim,
               lan: lanToJson(h.lan), mesh_peers: peers, bases: bases, base_names: names, bases_only: !!h.bases_only,
               failback: !!h.failback, fail_s: h.fail_s },
      usb: { mode: u.mode, offer_gateway: !!u.offer_gateway, lan: lanToJson(u.lan) },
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

  // blen: byte lengths of strings set by this request (slen), which can differ from u8len() of the
  // stored value when scpy() cut a character in half; values not in blen came from the base config.
  function validate(c, board, blen, backend) {
    var s = c.sys, f = c.wifi, h = c.halow, e = c.eth, u = c.usb, w = c.wan, i, j, k, v;
    backend = backendOf(board, backend);
    blen = blen || {};
    function blenOf(k, v) { return blen[k] != null ? blen[k] : u8len(v); }
    if (!halowModeAllowed(backend, h.mode)) return "This firmware's HaLow backend (Morse) supports only Disabled or Client / station";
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
    // Keep the web UI reachable: a LAN, or a WAN with remote admin on
    if (n === 0 && !(wans && s.remote_admin))
      return 'No LAN interface (Ethernet LAN, Wi-Fi AP, HaLow AP/mesh gateway or USB LAN) and remote admin is off: the web UI would be unreachable';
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
    var pf = c.port_forwards;
    for (i = 0; i < pf.length; i++) {
      var p = pf[i], udp = p.proto === 'udp';
      if (!p.ext_port || !p.port) return 'port forward: ports must be 1-65535';
      if (!p.enabled) continue;
      if ((!udp && p.ext_port === 80) || (udp && (p.ext_port === 53 || p.ext_port === 67 || p.ext_port === 5353)) ||
          (udp && p.ext_port === 5356 && s.share_clients))
        return 'port forward: external port ' + p.ext_port + '/' + (udp ? 'udp' : 'tcp') +
               ' is used by the router itself (web UI, DNS, DHCP, mDNS or client-list sharing)';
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
  var USB_MODES = ['off', 'lan'];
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

  // Every section of root on top of base: type and range checks only (parseInto), then -> {cfg, blen} | {err}.
  // posted: a user's change on top of the running config (POST /api/config), not a saved config.
  function parseInto(root, base, posted) {
    var c = dup(base), err = '', ok = true, o, s, v, blen = {};
    var legacyGiven = false, ifsGiven = {};

    function getStr(o, k, dst, key, size, lenKey) {
      var x = jstr(o, k);
      if (x === null) return;
      dst[key] = scpy(x, size);
      if (lenKey) blen[lenKey] = slen(x, size);
    }
    function getBool(o, k, dst, key) { var x = item(o, k, true); if (x && x.t === 'b') dst[key] = x.v; }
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
    function lanFromJson(o, l) {
      if (!isObj(o)) return true;
      if (!getIp(o, 'ip', l, 'ip') || !getIp(o, 'mask', l, 'mask') || !getIp(o, 'dhcp_start', l, 'dhcp_start') ||
          !getIp(o, 'dhcp_end', l, 'dhcp_end') || !getNum(o, 'lease_min', l, 'lease_min', 1, 10080))
        return false;
      getBool(o, 'dhcp', l, 'dhcp');
      getBool(o, 'nat', l, 'nat');
      return true;
    }

    if ((o = item(root, 'sys'))) {
      var oldPass = c.sys.admin_pass;
      getStr(o, 'hostname', c.sys, 'hostname', 32);
      getStr(o, 'admin_user', c.sys, 'admin_user', 32);
      getStr(o, 'admin_pass', c.sys, 'admin_pass', 64, 'admin_pass');
      if (!c.sys.admin_pass) {   // empty = unchanged
        c.sys.admin_pass = scpy(oldPass, 64);
        blen.admin_pass = slen(oldPass, 64);
      }
      getStr(o, 'ntp', c.sys, 'ntp', 64);
      getStr(o, 'tz', c.sys, 'tz', 48);
      getBool(o, 'remote_admin', c.sys, 'remote_admin');
      getBool(o, 'dns_proxy', c.sys, 'dns_proxy');
      getBool(o, 'mdns', c.sys, 'mdns');
      getBool(o, 'share_clients', c.sys, 'share_clients');
      ok = getIp(o, 'dns1', c.sys, 'dns1') && getIp(o, 'dns2', c.sys, 'dns2') &&
           getNum(o, 'wan_watchdog_min', c.sys, 'wan_watchdog_min', 0, 1440);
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
        var listErr = 'wan.order must be a list of interface names (eth, halow, wifi)', seq = [];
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
    }
    if (ok && (o = item(root, 'wifi'))) {
      if ((s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(WIFI_MODES, s)) !== null) c.wifi.mode = v;
        else { err = "wifi.mode: unknown value '" + s + "'"; ok = false; }
      }
      getStr(o, 'ap_ssid', c.wifi, 'ap_ssid', 33);
      getStr(o, 'ap_pass', c.wifi, 'ap_pass', 65, 'ap_pass');
      getBool(o, 'ap_hidden', c.wifi, 'ap_hidden');
      getStr(o, 'sta_ssid', c.wifi, 'sta_ssid', 33);
      getStr(o, 'sta_pass', c.wifi, 'sta_pass', 65);
      ok = ok && getNum(o, 'ap_channel', c.wifi, 'ap_channel', 1, WIFI_MAX_CHANNEL) &&
           getNum(o, 'ap_max_clients', c.wifi, 'ap_max_clients', 1, 10) &&
           getNum(o, 'tx_power_qdbm', c.wifi, 'tx_power_qdbm', 0, 84) &&
           lanFromJson(item(o, 'lan'), c.wifi.lan);
    }
    if (ok && (o = item(root, 'halow'))) {
      if ((s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(HALOW_MODES, s)) !== null) c.halow.mode = v;
        else { err = "halow.mode: unknown value '" + s + "'"; ok = false; }
      }
      getStr(o, 'region', c.halow, 'region', 8);
      c.halow.region = asciiUpper(c.halow.region);
      getStr(o, 'ssid', c.halow, 'ssid', 33);
      getStr(o, 'pass', c.halow, 'pass', 65, 'halow_pass');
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
    }
    if (ok && (o = item(root, 'usb'))) {
      if (!isObj(o)) { err = 'usb must be an object'; ok = false; }
      if (ok && item(o, 'mode') && jstr(o, 'mode') === null) { err = 'usb.mode must be a string'; ok = false; }
      if (ok && (s = jstr(o, 'mode')) !== null) {
        if ((v = modeFrom(USB_MODES, s)) !== null) c.usb.mode = v;
        else { err = "usb.mode: unknown value '" + s + "' (off or lan)"; ok = false; }
      }
      if (ok) getBool(o, 'offer_gateway', c.usb, 'offer_gateway');
      ok = ok && lanFromJson(item(o, 'lan'), c.usb.lan);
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
    if (ok && p !== 'none' && !ifsGiven[p]) {
      if (legacyGiven) c.wan.ifs[p] = addrOf(c.wan);
      // a single-WAN config moved to another interface: its one address block moves along (not
      // when the old WAN stays on as a second uplink: it keeps that block)
      else if (p !== primaryOf(base) && uplinksOf(base).length <= 1 && uplinksOf(c).length === 1) c.wan.ifs[p] = addrOf(base.wan);
    } else if (ok && p !== 'none' && legacyGiven && posted) {
      // Both given (a whole document): the legacy keys copy wan.ifs.<primary>. Compared with the
      // running config: a changed copy beside an unchanged wan.ifs.<primary> is the primary's new
      // block; a single WAN moved with neither copy changed takes the old WAN's block along (the
      // 1.2.0 page, a read-modify-write script); with both changed, each field is taken from where
      // it changed, and one changed differently in both is refused. (A saved config: wan.ifs wins.)
      var u = c.wan.ifs[p], uw = base.wan.ifs[p];
      if (p !== primaryOf(base) && uplinksOf(base).length <= 1 && uplinksOf(c).length === 1 &&
          sameAddr(c.wan, base.wan) && sameAddr(u, uw)) {
        c.wan.ifs[p] = addrOf(base.wan);   // the one WAN moved, neither copy changed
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
    if (ok && p === 'none' && legacyGiven && !ifsGiven.eth && !ifsGiven.wifi && !ifsGiven.halow)
      UL_ORDER.forEach(function (w) { c.wan.ifs[w] = addrOf(c.wan); });   // no uplink yet: keep the block for later
    if (ok && p !== 'none') UL_KEYS.forEach(function (k) { c.wan[k] = c.wan.ifs[p][k]; });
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

  function configRepair(text, def, board, backend) {
    var root = cjsonParse(text);
    if (!root) return { err: 'malformed JSON' };
    var fixed = '', res = null, err = '';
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
        // uplink rules, judged on the parsed modes (a missing key means the default one)
        var t = parseInto(root, def).cfg;
        if (t) {
          var ul = uplinksOf(t), wans = ul.length;
          // More uplinks than this firmware runs (only one-uplink Morse firmware gets here): keep
          // HaLow, else the first in wan.order.
          if (wans > maxUplinks(backend)) {
            var keep = isUplink(t, 'halow') ? 'halow' : ul[0];
            ul.forEach(function (x) {
              if (x !== keep) jsonSet(jsonSection(root, x), 'mode', { t: 's', v: x === 'wifi' ? 'ap' : 'off' });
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
        }
        if (!fixed) continue;
      }
      if (step === 1) delItem(root, 'port_forwards');
      if (step === 2) {
        var e = item(root, 'eth');
        if (e) { delItem(e, 'pins'); delItem(e, 'lan'); replaceItem(e, 'mode', { t: 's', v: 'off' }); }
      }
      if (step === 3) {
        ['eth', 'wifi', 'halow', 'usb'].forEach(function (k) { var o = item(root, k); if (o) delItem(o, 'lan'); });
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
  HLR.sampleConfig = function (board) { return sampleConfig(board); };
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
})();
