// HaLowRouter web UI demo: answers the UI's /api/* requests in the browser.
//
// The page is the real web UI (firmware/web/index.html, copied by
// firmware/tools/build_demo.py). This file replaces fetch() and XMLHttpRequest for
// /api/* URLs and answers from a simulated router: hlr-config.js (the firmware's
// config defaults, parsing and validation) and hlr-status.js (status, clients,
// channels, scans, ping and boot log that follow the configuration).
//
// Settings are kept in this browser only (localStorage), so a reload keeps them.
// Saving settings, Reboot, Factory reset and a firmware upload "reboot" the
// simulated router: it stops answering for a few seconds, like a real unit.
//
// The banner's Board list starts the demo over as a Heltec RC32 base unit, as an RC32 on a phone
// (the phone on the USB port is its router: usb.mode "wan", SegAP's "Phone is the router") or as a
// Seeed XIAO.
//
// LoRa: GET /api/lora/ping, POST /api/lora/cmd and /api/lora/advert answer from a simulated peer
// (the link's peers in the status), with round trips like the bench units (SF9 ~640 ms, FLRC ~20 ms).
//
// Provisioning mode (?provision=1&board=rc32|xiao, used by the web flasher's settings editor in
// an iframe): starts from the factory defaults, saves without a simulated reboot, keeps its own
// settings per board, tells the parent page about every save (postMessage {type:'hlr-config'}),
// and hides what only a running unit has (status pages, scans, firmware upload, reboot).
(function () {
  'use strict';
  var QS = new URLSearchParams(location.search);
  var PROV = QS.get('provision') === '1';
  var PROV_BOARD = QS.get('board') === 'xiao' ? 'xiao' : 'rc32';
  var KEY = PROV ? 'hlr-prov-v1-' + PROV_BOARD : 'hlr-demo-v1';
  var FW = '1.11.0';            // the simulated firmware (hlr-config.js / hlr-status.js): the current release
  var DOWN_MS = 7000;           // simulated reboot: no answers for this long
  var BOOT_AT = Date.now();     // page load, for counters that move
  var HLR = window.HLR || {};
  var realFetch = window.fetch ? window.fetch.bind(window) : null;
  var RealXHR = window.XMLHttpRequest;

  // ---------------------------------------------------------------- state
  var st = null;

  function load() {
    try {
      var t = localStorage.getItem(KEY);
      if (!t) return null;
      var s = JSON.parse(t);
      if (s && s.v === 1 && s.cfg) {
        // kept by the 1.2.0 demo: the unit is "updated", and configLoad() reads the old settings
        s.cfg = HLR.exportConfig(HLR.loadSavedConfig(JSON.stringify(s.cfg), s.board).cfg);
        if (s.fw === '1.2.0') s.fw = FW;
        s.v = 2;
      }
      if (s && s.v === 2 && s.cfg) {
        // kept by an older demo: fill in the sections added since (gps, battery...), as the firmware does
        try { s.cfg = HLR.exportConfig(HLR.loadSavedConfig(JSON.stringify(s.cfg), s.board).cfg); } catch (e) {}
        // and a unit saved on an older release runs the current one (a demo "update" past it is kept)
        if (!s.fw || verNum(s.fw) < verNum(FW)) s.fw = FW;
        return s;
      }
    } catch (e) {}
    return null;
  }
  function persist() { try { localStorage.setItem(KEY, JSON.stringify(st)); } catch (e) {} }

  function pad(n) { return (n < 10 ? '0' : '') + n; }
  function stamp(ms) {
    var d = new Date(ms);
    return pad(d.getMonth() + 1) + '-' + pad(d.getDate()) + ' ' + pad(d.getHours()) + ':' + pad(d.getMinutes()) + ':' + pad(d.getSeconds());
  }
  function log(line, ms) {
    st.log.push(stamp(ms || Date.now()) + ' ' + line);
    if (st.log.length > 400) st.log.splice(0, st.log.length - 400);
  }
  function bootLines(atMs) {
    st.log = [];
    var lines = [];
    try { lines = HLR.bootLog(st.cfg, st.board, st.resetReason, { usbPaused: st.usbPaused || '' }) || []; } catch (e) { lines = ['HaLowRouter booting']; }
    lines.forEach(function (l, i) {
      log(String(l).replace(/^HaLowRouter [^ ]+ booting/, 'HaLowRouter ' + st.fw + ' booting'), atMs + Math.min(i, 8) * 250);
    });
  }

  // world: the starting example ('' or "phone": the RC32 with a phone on USB as its router)
  function fresh(board, world) {
    if (PROV) {   // the factory defaults of the board to flash; no sample data, no fake log
      st = { v: 2, board: board, cfg: HLR.defaults(board), bootAt: Date.now(), resetReason: 'power-on',
             downUntil: 0, fw: FW, log: [] };
      persist();
      return;
    }
    world = board === 'rc32' && world === 'phone' ? 'phone' : '';
    var cfg = HLR.sampleConfig ? HLR.sampleConfig(board, world) : HLR.defaults(board);
    st = { v: 2, board: board, world: world, cfg: cfg, bootAt: Date.now() - (3 * 3600 + 17 * 60) * 1000, resetReason: 'power-on',
           downUntil: 0, fw: FW, log: [] };
    bootLines(st.bootAt);
    log('wifi: AP client DA:64:0C:CC:51:6F joined', st.bootAt + 21000);
    log('wifi: AP client 3C:22:FB:10:7A:02 joined', st.bootAt + 754000);
    persist();
  }

  // Reboot the simulated unit: offline for DOWN_MS, then a fresh boot (the log is RAM only).
  // cause: the restart record netRestart() leaves for sys.last_restart (config, reboot, factory,
  // ota, and dfu for the reboot for flashing).
  function reboot(reason, usbPaused, cause) {
    var at = Date.now() + 1500;   // the firmware replies first, then restarts
    st.resetReason = reason || 'software';
    st.nextUsbPaused = usbPaused || '';   // "Reboot for flashing": USB networking off for one boot
    st.nextRestart = cause ? { cause: cause, uptimeS: Math.floor((at - st.bootAt) / 1000) } : null;
    st.downUntil = at + DOWN_MS;
    st.pendingBoot = true;
    st.lora = {};   // the radio's counters start again
    st.gpsHost = null;   // RAM only
    persist();
  }
  function checkBoot() {
    if (st.pendingBoot && Date.now() >= st.downUntil) {
      st.pendingBoot = false;
      st.usbPaused = st.nextUsbPaused || '';
      st.nextUsbPaused = '';
      st.lastRestart = st.nextRestart || null;
      st.nextRestart = null;
      // the uplink engine's and the BASE selector's state is RAM only: no pin, no hold, no switches yet
      st.pin = st.hold = '';
      st.holdUntil = st.holdThen = st.lastSwitch = null;
      st.switches = 0;
      st.basePin = '';
      st.baseManual = false;
      st.baseMoveAt = st.lastBaseMove = st.hscan = null;
      st.baseBl = {};
      st.baseMoves = 0;
      st.meshPin = st.meshSwitches = 0;   // a mesh point's gateway choice: RAM only too
      st.meshLast = null;
      st.bootAt = st.downUntil;
      bootLines(st.bootAt);
      persist();
    }
  }
  function offline() { checkBoot(); return st.pendingBoot && Date.now() >= st.downUntil - DOWN_MS; }

  // A switch the uplink engine held back after "auto" (the failback time, or the 10 s between
  // automatic switches) happens when its time comes.
  function settle() {
    if (!st.hold || st.holdUntil == null) return;
    var at = st.bootAt + st.holdUntil * 1000, s = st.holdThen;
    if (Date.now() < at) return;
    log('wan: switched ' + s.from + ' -> ' + s.to + ' (' + s.reason + ')', at);
    st.switches = (st.switches || 0) + 1;
    st.lastSwitch = s;
    st.hold = '';
    st.holdUntil = st.holdThen = null;
    persist();
  }

  function rt() {
    return { uptimeS: Math.max(0, Math.floor((Date.now() - st.bootAt) / 1000)), nowS: Math.floor(Date.now() / 1000),
             resetReason: st.resetReason, configWarning: HLR.configWarning ? HLR.configWarning(st.cfg, st.board) : '',
             usbPaused: st.usbPaused || '',
             tick: Math.floor((Date.now() - BOOT_AT) / 1000),
             pin: st.pin || '', hold: st.hold || '', holdUntilS: st.holdUntil == null ? null : st.holdUntil,
             switches: st.switches || 0, lastSwitch: st.lastSwitch || null, lastRestart: st.lastRestart || null,
             basePin: st.basePin || '', baseManual: !!st.baseManual, baseMoveAt: st.baseMoveAt == null ? null : st.baseMoveAt,
             baseBl: st.baseBl || {}, baseMoves: st.baseMoves || 0, lastBaseMove: st.lastBaseMove || null,
             meshPin: st.meshPin || 0, meshSwitches: st.meshSwitches || 0, meshLast: st.meshLast || null,
             lora: st.lora || {}, dispPage: st.dispPage || 1, gpsHost: st.gpsHost || null };
  }

  // ---------------------------------------------------------------- LoRa (lora.cpp, webui.cpp)
  // One peer answers every ping; the link's peers (from the simulated status) answer commands.
  // Round trips follow the modem: about 640 ms for SF9 / 125 kHz, about 20 ms over FLRC.
  function loraNow() { return HLR.status(st.cfg, st.board, rt()).lora; }
  function loraUsable(L) {   // radioUsable()
    if (L.state === 'ready' && L.mode !== 'meshcore') return '';
    if (L.state === 'ready') return 'the radio runs MeshCore (lora.mode meshcore): ping and link commands need mode ping or link';
    return L.state === 'off' ? 'LoRa is disabled (lora.enabled)' : L.error || 'LoRa is still starting';
  }
  function loraRtt(L) {
    if (L.modem === 'flrc') return 18;
    var sym = Math.pow(2, L.sf) / L.bw_khz;   // ms per symbol; a ping and its pong are about 75 symbols each (bench: 640 ms at SF9)
    return Math.round(2 * 75 * sym * (L.cr + 3) / 8 + 30);
  }
  function loraPing(n) {
    var L = loraNow(), e = loraUsable(L);
    if (e) return { err: e };
    var lo = st.lora || (st.lora = {}), rtt = loraRtt(L), peer = L.last_from || 'halow-router-9a1c', replies = [], sum = 0;
    for (var i = 0; i < n; i++) {
      var x = rtt + ((i * 7) % 13) - 6;
      sum += x;
      replies.push({ seq: (lo.seq = (lo.seq || 0) + 1), from: peer, rtt_ms: x, rssi: -48.5, snr: L.modem === 'flrc' ? 0 : 11.25,
                     peer_rssi: -47, peer_snr: L.modem === 'flrc' ? 0 : 11.5 });
    }
    lo.pingSent = (lo.pingSent || 0) + n; lo.pingOk = (lo.pingOk || 0) + n; lo.lastRtt = replies[n - 1].rtt_ms;
    lo.tx = (lo.tx || 0) + n; lo.rx = (lo.rx || 0) + n;
    persist();
    return { ms: n * rtt, body: { replies: replies, sent: n, received: n, avg_rtt_ms: Math.round(sum / n) } };
  }
  function loraCmd(peerIn, cmd) {   // loraLinkCmd()
    var L = loraNow(), e = loraUsable(L);
    if (e) return { err: e };
    if (L.mode !== 'link') return { err: 'link commands need lora.mode link' };
    if (['status', 'reboot', 'halow'].indexOf(cmd) < 0) return { err: 'command must be status, reboot or halow' };
    var pe = (L.link.peers || []).filter(function (x) { return x.node_id === String(peerIn).toUpperCase() || x.name === peerIn; })[0];
    if (!pe) return { err: "no link peer '" + peerIn + "' (node id or name of a unit whose beacons we heard)" };
    var ok = true, text;
    if (cmd === 'status')
      text = 'HaLow ' + (pe.halow_up ? 'up' : 'down') + ', uplink ' + (pe.wan_up ? pe.wan : 'down') + ', up ' + pe.uptime_s + ' s, fw ' + pe.fw;
    else if (!pe.remote_cmds) { ok = false; text = 'remote commands are off on this unit (lora.link.remote_cmds)'; }
    else if (cmd === 'reboot') text = 'rebooting';
    else if (pe.role === 'remote') text = 'HaLow reconnecting';
    else { ok = false; text = 'not a HaLow client'; }
    var lo = st.lora || (st.lora = {}), rtt = L.modem === 'flrc' ? 17 + (lo.cmds || 0) % 5 : loraRtt(L) * 2 + 80;
    lo.cmds = (lo.cmds || 0) + 1; lo.tx = (lo.tx || 0) + 2; lo.rx = (lo.rx || 0) + 2;
    persist();
    return { ms: rtt + 300, body: { peer: pe.name, node_id: pe.node_id, command: cmd, ok: ok, reply: text, rtt_ms: rtt, rssi: pe.rssi } };
  }

  // ---------------------------------------------------------------- online update (fwupdate.cpp)
  // Made up: a check takes 1.5 s and finds the next patch release; an install "downloads" for
  // 8 s, writes for 2 s, then the unit restarts on the new version. Nothing is fetched.
  var FWUP_BUSY = ['checking', 'downloading', 'flashing', 'rebooting'], FWUP_SIZE = 2183424;
  function verNum(v) { var p = String(v).split('.').map(Number); return (p[0] || 0) * 1e6 + (p[1] || 0) * 1e3 + (p[2] || 0); }
  function fwupAsset(v) { return (st.board === 'xiao' ? 'HaLowRouter-xiao-v' : 'HaLowRouter-v') + v + '.bin'; }
  function fwupStatus() {
    var f = st.fwup || (st.fwup = { state: 'idle', t: 0, latest: '', checked: null, ver: '' }), now = Date.now();
    if (f.state === 'checking' && now - f.t > 1500) {
      var p = String(st.fw).split('.').map(Number);
      f.latest = p[0] + '.' + p[1] + '.' + (p[2] + 1);
      f.checked = now;
      f.state = 'idle';
      log('fwup: latest stable release ' + f.latest + ', this unit runs ' + st.fw + ' (update available)');
      persist();
    }
    if (f.state === 'downloading' && now - f.t > 8000) {
      f.state = 'flashing';
      f.t = now;
      log('fwup: ' + fwupAsset(f.ver) + ' downloaded, ' + FWUP_SIZE + ' bytes in 8 s');
      persist();
    }
    if (f.state === 'flashing' && now - f.t > 2000) {
      f.state = 'rebooting';
      f.t = now;
      log('ota: ' + FWUP_SIZE + ' bytes erased + written to app1 in 1904 ms');
      log('fwup: firmware ' + f.ver + ' written, restarting');
      st.fw = f.ver;
      reboot('software', '', 'ota');
    }
    if (f.state === 'rebooting' && !st.pendingBoot) f.state = 'idle';   // back up on the new version
    var done = f.state === 'downloading' ? Math.min(FWUP_SIZE, Math.round(FWUP_SIZE * (now - f.t) / 8000))
             : f.state === 'flashing' || f.state === 'rebooting' ? FWUP_SIZE : 0;
    var s = st.cfg.sys;
    return { installed: st.fw, board: st.board, state: f.state, latest: f.latest,
             newer: !!f.latest && verNum(f.latest) > verNum(st.fw), asset: f.latest ? fwupAsset(f.latest) : '',
             checked_s: f.checked == null ? null : Math.floor((now - f.checked) / 1000), error: '',
             installing: FWUP_BUSY.indexOf(f.state) > 0 ? f.ver : '', done: done, total: done ? FWUP_SIZE : 0,
             auto: { on: !!s.auto_update, hour: s.update_hour == null ? 4 : s.update_hour, clock: true, last: '', skip: '' } };
  }

  // ---------------------------------------------------------------- API
  function json(obj, status) { return { status: status || 200, type: 'application/json', body: JSON.stringify(obj) }; }
  function ok(msg, rb) { return json({ ok: true, msg: msg || 'ok', reboot: !!rb }); }
  function err(msg, status) { return json({ ok: false, error: msg }, status || 400); }
  function wait(ms) { return new Promise(function (r) { setTimeout(r, ms); }); }

  // Returns a promise of {status, type, body} or rejects like a dropped connection.
  function handle(method, url, body) {
    if (offline()) return wait(1200).then(function () { throw new TypeError('Failed to fetch'); });
    settle();
    var u = new URL(url, location.href), p = u.pathname.replace(/^.*?\/api\//, '/api/'), q = u.searchParams;
    var cfg = st.cfg, board = st.board;
    var r = function (x) { return Promise.resolve(x); };
    if (method === 'GET') {
      switch (p) {
        case '/api/status': {
          var s = HLR.status(cfg, board, rt());
          if (s && s.sys) s.sys.fw = st.fw;
          return r(json(s));
        }
        case '/api/clients': return r(json(HLR.clients(cfg, board, rt())));
        case '/api/gps': return r(json(HLR.status(cfg, board, rt()).gps));
        case '/api/display/items': return r(json(HLR.displayItems()));
        case '/api/gps/raw': {   // gps.cpp gpsRawJson: the last sentences of the demo world's receiver
          var gs = HLR.status(cfg, board, rt()).gps;
          return r(json({ lines: gs.state === 'running' ? HLR.gpsNmea(gs) : [] }));
        }
        case '/api/config': return r(json(q.get('export') === '1' ? HLR.exportConfig(cfg) : HLR.publicConfig(cfg)));
        case '/api/channels': return r(json(HLR.channels(q.get('region') || 'US', board)));
        case '/api/scan/halow': {
          if (q.get('async') === '1') {   // a client's background scan: started, then polled
            var a = HLR.scanHalowAsync(cfg, board, rt(), st.hscan, q.get('start') === '1', Date.now());
            st.hscan = a.scan;
            return wait(150).then(function () { return json(a.body, a.status); });
          }
          return wait(2500).then(function () { return json(HLR.scanHalow(cfg, board)); });
        }
        case '/api/scan/wifi': return wait(1800).then(function () { return json(HLR.scanWifi(cfg, board)); });
        case '/api/ping': return wait(900).then(function () {
          var res = HLR.ping(q.get('host') || '', cfg, board, 0, rt());
          return res && res.ok === false ? err(res.error, res.status || 400) : json(res);
        });
        case '/api/log': return r({ status: 200, type: 'text/plain', body: st.log.join('\n') + '\n' });
        case '/api/lora/ping': {   // count 1-5; blocks like /api/ping
          var cn = q.has('count') ? parseInt(q.get('count'), 10) || 0 : 1;
          if (cn < 1 || cn > 5) return r(err('count must be 1-5'));
          var lp = loraPing(cn);
          return lp.err ? wait(300).then(function () { return err(lp.err); }) : wait(lp.ms).then(function () { return json(lp.body); });
        }
        case '/api/fwup':
          if (PROV) return r(err('not available before flashing', 409));
          return r(json(fwupStatus()));
      }
    } else if (method === 'POST') {
      switch (p) {
        case '/api/config': {
          var res = HLR.applyConfig(cfg, body || '', board);
          if (!res.ok) { log('web: config rejected: ' + res.error); persist(); return r(err(res.error, res.status || 400)); }
          if (PROV) {   // kept for the flashing page: no reboot, and the parent hears about every save
            st.cfg = res.cfg;
            persist();
            notifyParent();
            return r(ok('kept for flashing'));
          }
          // only live settings changed (halow.ap_isolate, wifi.blocked, sys.auto_update, sys.update_hour): applied at
          // once, without the reboot (configSaveJson)
          var was = JSON.parse(JSON.stringify(cfg)), n = res.cfg;
          was.halow.ap_isolate = !!n.halow.ap_isolate;
          was.wifi.blocked = (n.wifi.blocked || []).slice();
          was.sys.auto_update = !!n.sys.auto_update;
          was.sys.update_hour = n.sys.update_hour;
          var isoCh = !!cfg.halow.ap_isolate !== !!n.halow.ap_isolate,
              blkCh = (cfg.wifi.blocked || []).join() !== (n.wifi.blocked || []).join(),
              updCh = !!cfg.sys.auto_update !== !!n.sys.auto_update || cfg.sys.update_hour !== n.sys.update_hour;
          if ((isoCh || blkCh || updCh) && JSON.stringify(HLR.exportConfig(was)) === JSON.stringify(HLR.exportConfig(n))) {
            st.cfg = n;
            if (isoCh) log('config: halow.ap_isolate=' + !!n.halow.ap_isolate + ' applied without a restart');
            if (blkCh) log('config: wifi.blocked (' + n.wifi.blocked.length + ' devices) applied without a restart');
            if (updCh) log('config: sys.auto_update=' + !!n.sys.auto_update + ', sys.update_hour=' + n.sys.update_hour +
                           ' applied without a restart');
            persist();
            return r(ok('saved and applied'));
          }
          st.cfg = res.cfg;
          var apply = q.get('apply') !== '0';
          log('web: configuration saved' + (apply ? ', rebooting to apply' : ' (applies at next reboot)'));
          if (apply) reboot('software', '', 'config'); else persist();
          return r(ok(apply ? 'saved' : 'saved, applies at next reboot', apply));
        }
        case '/api/lora/cmd': {   // the backup link: a command on another unit
          var f = new URLSearchParams(typeof body === 'string' ? body : '');
          var lc = loraCmd(f.get('peer') || q.get('peer') || '', f.get('cmd') || q.get('cmd') || '');
          if (lc.err) return wait(400).then(function () { return err(lc.err, 409); });
          if (lc.body.command === 'reboot' || lc.body.command === 'halow') log('lora link: ' + lc.body.command + ' sent to ' + lc.body.peer);
          return wait(lc.ms).then(function () { return json(lc.body); });
        }
        case '/api/display': {   // display.cpp displayCommand
          var dc = '';
          try { dc = String(JSON.parse(body || '{}').cmd || '').trim(); } catch (e) { dc = ''; }
          var dd = cfg.display || { enabled: false, pages: [] }, on = dd.enabled && board !== 'xiao', np = (dd.pages || []).length;
          if (!dc) return r(err('send {"cmd":"next"}', 409));
          if (!on) return r(err('the display is not running (display.enabled)', 409));
          st.dispPage = st.dispPage || 1;
          if (dc === 'next') { st.dispPage = st.dispPage % np + 1; persist(); return r(json({ ok: true, msg: 'page ' + st.dispPage })); }
          if (/^page /.test(dc)) {
            var pn = parseInt(dc.slice(5), 10) || 0;
            if (pn < 1 || pn > np) return r(err('page 1-' + np, 409));
            st.dispPage = pn; persist(); return r(json({ ok: true, msg: 'page ' + pn }));
          }
          if (dc === 'test') return r(json({ ok: true, msg: 'colour bars for 10 s: red, green, blue, white, yellow, cyan, magenta, black from the left; a white square at the bottom right' }));
          if (dc === 'wake' || dc === 'sleep') return r(json({ ok: true, msg: '' }));
          return r(err('usage: display [next|page <n>|test|wake|sleep]', 409));
        }
        case '/api/gps/probe': {   // gps.cpp gpsProbe
          if (!HLR.status(cfg, board, rt()).gps.enabled) return r(err('GPS is off (gps.enabled)', 409));
          return r(json({ ok: true }));
        }
        case '/api/gps/position': {   // gps.cpp gpsHostSet
          var gp = null;
          try { gp = JSON.parse(body || ''); } catch (e) { gp = null; }
          if (!gp || typeof gp !== 'object') return r(err('send {"lat":..,"lon":..} or {"clear":true}'));
          if (gp.clear === true) { st.gpsHost = null; persist(); return r(json({ ok: true })); }
          var lim = { lat: [-90, 90], lon: [-180, 180], alt_m: [-1000, 100000], acc_m: [0, 1000000], age_s: [0, 31536000], ttl_s: [1, 86400] };
          for (var gk in lim) {
            var gv = gp[gk];
            if (gk !== 'lat' && gk !== 'lon' && gv == null) continue;
            if (typeof gv !== 'number' || !(gv >= lim[gk][0] && gv <= lim[gk][1]))
              return r(err(gk + ' must be a number between ' + lim[gk][0] + ' and ' + lim[gk][1]));
          }
          st.gpsHost = { lat: gp.lat, lon: gp.lon, alt_m: gp.alt_m, acc_m: gp.acc_m, age_s: gp.age_s || 0, ttl_s: gp.ttl_s || 120,
                         src: String(gp.src || 'host').slice(0, 15), at: Date.now() };
          persist();
          return r(json({ ok: true }));
        }
        case '/api/lora/advert': {   // MeshCore: send our advert now
          var la = loraNow();
          if (la.mode !== 'meshcore' || la.state !== 'ready') return r(err('MeshCore is not running (lora.mode meshcore, and the radio ready)', 409));
          st.lora = st.lora || {}; st.lora.adverts = (st.lora.adverts || 0) + 1; persist();
          return r(json({ ok: true }));
        }
        case '/api/log/clear': st.log = []; persist(); return r(ok());
        case '/api/mgmt/arm': return r(json({ ok: true, open: false, remaining_s: 1800, blocked: 'the demo has no management server' }));
        case '/api/mgmt/unpair': return r(ok('unpaired'));
        case '/api/reboot':
          if (PROV) return r(err('not available before flashing', 409));
          log('web: reboot requested'); reboot('software', '', 'reboot'); return r(ok('rebooting', true));
        case '/api/factory':
          if (PROV) {   // back to the board's factory defaults, kept for flashing
            st.cfg = HLR.defaults(board);
            persist();
            notifyParent();
            return r(ok('factory defaults restored'));
          }
          log('web: factory reset requested');
          st.cfg = HLR.defaults(board);
          reboot('software', '', 'factory');
          return r(ok('factory defaults restored', true));
        case '/api/uplink/use': {   // "Use now": until the next restart; "auto" hands back to the engine
          var u2 = HLR.uplinkUse(cfg, board, rt(), q.get('iface') || '');
          if (!u2.ok) return r(err(u2.error, u2.status));
          u2.log.forEach(function (l) { log(l); });
          st.pin = u2.pin;
          st.hold = u2.hold;
          st.holdUntil = u2.holdUntilS;
          st.holdThen = u2.then;
          if (u2.sw) {
            log('wan: switched ' + u2.sw.from + ' -> ' + u2.sw.to + ' (' + u2.sw.reason + ')');
            st.switches = (st.switches || 0) + 1;
            st.lastSwitch = u2.sw;
          }
          persist();
          return r(json({ ok: true, active: u2.active }));
        }
        case '/api/mesh/use': {   // a mesh point: a gateway chosen with Use (until auto or a restart), or automatic
          var m2 = HLR.meshUse(cfg, board, rt(), q.get('gw') || '');
          if (!m2.ok) return r(err(m2.error, m2.status));
          m2.log.forEach(function (l) { log(l); });
          st.meshPin = m2.pin;
          if (m2.sw) {
            st.meshSwitches = (st.meshSwitches || 0) + 1;
            st.meshLast = m2.sw;
          }
          persist();
          return r(json({ ok: true, msg: m2.msg }));
        }
        case '/api/halow/switch': {   // a BASE chosen by hand, the next BASE, or automatic again
          var b2 = HLR.halowSwitch(cfg, board, rt(), q.get('to') || '');
          if (!b2.ok) return r(err(b2.error, b2.status));
          b2.log.forEach(function (l) { log(l); });
          st.baseManual = b2.manual;
          if (b2.pin) {
            st.basePin = b2.pin;
            st.baseMoveAt = b2.moveAt;
            st.baseBl = b2.bl;
            st.baseMoves = (st.baseMoves || 0) + 1;
            st.lastBaseMove = b2.move;
          }
          persist();
          return r(json(b2.reply));
        }
        case '/api/fwup/check': {
          if (PROV) return r(err('not available before flashing', 409));
          var f0 = fwupStatus();
          if (FWUP_BUSY.indexOf(f0.state) >= 0) return r(err('an update check or install is already running', 409));
          st.fwup.state = 'checking';
          st.fwup.t = Date.now();
          persist();
          return r(json(fwupStatus()));
        }
        case '/api/fwup/install': {
          if (PROV) return r(err('not available before flashing', 409));
          var f1 = fwupStatus(), v = q.get('version') || '';
          if (!/^\d+\.\d+\.\d+$/.test(v)) return r(err('version must look like 1.3.1'));
          if (!f1.latest) return r(err('check for updates first', 409));
          if (v !== f1.latest) return r(err('v' + v + ' is not the newest stable release (' + f1.latest + ')', 409));
          if (verNum(v) <= verNum(st.fw)) return r(err('v' + v + ' is not newer than this firmware (' + st.fw + ')', 409));
          if (FWUP_BUSY.indexOf(f1.state) >= 0) return r(err('an update check or install is already running', 409));
          log('web: online update to ' + v + ' requested');
          log('fwup: downloading ' + fwupAsset(v));
          st.fwup.state = 'downloading';
          st.fwup.t = Date.now();
          st.fwup.ver = v;
          persist();
          return r(json(fwupStatus()));
        }
        case '/api/usb/flashmode':
          if (PROV) return r(err('not available before flashing', 409));
          if (!(cfg.usb && (cfg.usb.mode === 'lan' || cfg.usb.mode === 'wan')))   // usbnetActive(): LAN or uplink
            return r(err('USB networking is not running; the USB port is already the USB-Serial/JTAG port', 409));
          if (st.usbPaused)
            return r(err('USB networking is not running; the USB port is already the USB-Serial/JTAG port', 409));
          log('web: reboot for flashing (USB networking paused for one boot)');
          reboot('software', 'maintenance', 'dfu');
          return r(ok('rebooting with USB networking paused for one boot', true));
      }
    }
    return r({ status: 404, type: 'text/plain', body: 'Not found' });
  }

  function isApi(url) {
    try { return /\/api\//.test(new URL(url, location.href).pathname); } catch (e) { return false; }
  }

  window.fetch = function (input, init) {
    var url = typeof input === 'string' ? input : (input && input.url) || String(input);
    if (!isApi(url)) return realFetch ? realFetch(input, init) : Promise.reject(new TypeError('fetch unavailable'));
    init = init || {};
    var method = (init.method || 'GET').toUpperCase();
    var body = typeof init.body === 'string' ? init.body
             : typeof URLSearchParams !== 'undefined' && init.body instanceof URLSearchParams ? init.body.toString() : '';
    return handle(method, url, body).then(function (x) {
      return new Response(x.body, { status: x.status, headers: { 'Content-Type': x.type, 'Cache-Control': 'no-store' } });
    });
  };

  // ---------------------------------------------------------------- firmware upload (XHR)
  // Checks the file like the firmware does before writing it: ESP32 image magic, the
  // HLRBOARD tag (an image for another board is refused), then "flashes" and reboots.
  function otaCheck(buf) {
    var b = new Uint8Array(buf);
    if (b.length < 4) return { error: 'image too small' };
    if (b[0] !== 0xE9) return { error: 'not an ESP32 firmware image (bad magic byte)' };
    var txt = '';
    var tags = [];
    // scan for HLRBOARD=<board>;HLRHALOW=<backend>;
    var key = [72, 76, 82, 66, 79, 65, 82, 68, 61];   // "HLRBOARD="
    for (var i = 0; i + key.length < b.length; i++) {
      if (b[i] !== 72) continue;
      var m = true;
      for (var k = 1; k < key.length; k++) if (b[i + k] !== key[k]) { m = false; break; }
      if (!m) continue;
      txt = '';
      for (var j = i; j < Math.min(b.length, i + 64) && b[j] >= 32 && b[j] < 127; j++) txt += String.fromCharCode(b[j]);
      var mm = /^HLRBOARD=([a-z0-9_]+);HLRHALOW=([a-z0-9_]+);/.exec(txt);
      if (mm) tags.push({ board: mm[1], halow: mm[2] });
    }
    var uniq = {};
    tags.forEach(function (t) { uniq[t.board + '/' + t.halow] = t; });
    var keys = Object.keys(uniq);
    if (keys.length > 1) return { error: 'wrong firmware for this board: the image has conflicting board tags' };
    if (!keys.length) {
      if (st.board === 'xiao')
        return { error: "wrong firmware for this board: the image has no XIAO board tag: an RC32 build would hang in Heltec's license check on this board" };
    } else {
      var t = uniq[keys[0]];
      if (t.board !== st.board) return { error: 'wrong firmware for this board: this image is for the ' + t.board + ' board; this unit is ' + st.board };
      if (st.board === 'xiao' && t.halow !== 'morse') return { error: 'wrong firmware for this board: XIAO images must use the Morse HaLow backend (image: ' + t.halow + ')' };
    }
    // esp_app_desc_t.version (offset 0x30 in an app image), e.g. "1.2.0"
    var ver = '';
    if (b.length > 0x50 && b[0x20] === 0x32 && b[0x21] === 0x54 && b[0x22] === 0xCD && b[0x23] === 0xAB)
      for (var v = 0x30; v < 0x50 && b[v]; v++) ver += String.fromCharCode(b[v]);
    return { ok: true, version: ver };
  }

  function FakeXHR() {
    this.readyState = 0; this.status = 0; this.responseText = ''; this.upload = {};
    this._h = {}; this._real = null;
  }
  FakeXHR.prototype.open = function (method, url) {
    this._method = String(method).toUpperCase(); this._url = url;
    if (!isApi(url)) { this._real = new RealXHR(); this._real.open.apply(this._real, arguments); }
    this.readyState = 1;
  };
  FakeXHR.prototype.setRequestHeader = function (k, v) { if (this._real) this._real.setRequestHeader(k, v); else this._h[k] = v; };
  FakeXHR.prototype.getResponseHeader = function (k) { return /content-type/i.test(k) ? 'application/json' : null; };
  FakeXHR.prototype.abort = function () { this._aborted = true; };
  FakeXHR.prototype.send = function (body) {
    var x = this;
    if (x._real) {
      var r = x._real;
      ['onload', 'onerror', 'onreadystatechange'].forEach(function (ev) { r[ev] = function () { x.status = r.status; x.responseText = r.responseText; x.readyState = r.readyState; if (x[ev]) x[ev].apply(x, arguments); }; });
      if (x.upload.onprogress) r.upload.onprogress = x.upload.onprogress;
      return r.send(body);
    }
    var file = body && body.get ? body.get('firmware') : null;
    var done = function (status, obj) {
      if (x._aborted) return;
      x.readyState = 4; x.status = status; x.responseText = JSON.stringify(obj);
      if (x.onload) x.onload();
    };
    if (offline()) { setTimeout(function () { if (x.onerror) x.onerror(); }, 1200); return; }
    if (!/\/api\/ota/.test(x._url) || x._method !== 'POST') { setTimeout(function () { done(404, { ok: false, error: 'Not found' }); }, 100); return; }
    if (PROV) { setTimeout(function () { done(409, { ok: false, error: 'not available before flashing' }); }, 100); return; }
    if (!file) { setTimeout(function () { done(500, { ok: false, error: 'update failed: no firmware image received' }); }, 300); return; }
    var size = file.size || 0;
    var reader = new FileReader();
    reader.onerror = function () { if (x.onerror) x.onerror(); };
    reader.onload = function () {
      var c = otaCheck(reader.result);
      // simulated upload at about 600 kbit/s (a real RC32 over its own AP), capped at 12 s
      var total = Math.min(12000, Math.max(1500, size * 8 / 600));
      var t0 = Date.now();
      var failAt = c.ok ? 2 : 0.03;   // a refused image fails right after its header arrives
      var timer = setInterval(function () {
        var f = Math.min(1, (Date.now() - t0) / total);
        if (x.upload.onprogress) x.upload.onprogress({ lengthComputable: true, loaded: Math.round(f * size), total: size });
        if (f >= failAt || f >= 1) {
          clearInterval(timer);
          if (!c.ok) {
            log('ota: ' + c.error);
            persist();
            return done(500, { ok: false, error: 'update failed: ' + c.error });
          }
          log('ota: firmware updated, rebooting');
          if (c.version) st.fw = c.version;
          reboot('software', '', 'ota');
          done(200, { ok: true, msg: 'firmware updated', reboot: true });
        }
      }, 150);
    };
    reader.readAsArrayBuffer(file);
  };
  window.XMLHttpRequest = FakeXHR;

  // "Download backup" is a plain link to /api/config?export=1: answer it with a file.
  document.addEventListener('click', function (e) {
    var a = e.target && e.target.closest ? e.target.closest('a[href]') : null;
    if (!a || !isApi(a.getAttribute('href'))) return;
    e.preventDefault();
    if (offline()) return;
    var blob = new Blob([JSON.stringify(HLR.exportConfig(st.cfg))], { type: 'application/json' });
    var link = document.createElement('a');
    link.href = URL.createObjectURL(blob);
    link.download = (st.cfg.sys && st.cfg.sys.hostname || 'halow-router') + '-config.json';
    document.body.appendChild(link); link.click(); link.remove();
    setTimeout(function () { URL.revokeObjectURL(link.href); }, 2000);
  }, true);

  // ---------------------------------------------------------------- provisioning
  // The flasher page (same origin) gets the whole exported config after every save.
  function notifyParent() {
    if (!PROV || window.parent === window) return;
    try {
      window.parent.postMessage({ type: 'hlr-config', board: st.board, cfg: HLR.exportConfig(st.cfg) }, location.origin);
    } catch (e) {}
  }

  // What only a running unit has: status and log pages, scans (they would list made-up
  // networks), the USB host card, firmware upload, reboot. Settings, backup and restore stay.
  function provisionUi() {
    var css = document.createElement('style');
    css.textContent =
      'nav a[data-p=status],nav a[data-p=clients],nav a[data-p=tools],nav a[data-p=log],nav .grp:first-child{display:none!important}' +
      'button[onclick="scanWifi()"],button[onclick^="basePick"],#basePick,#wifiScan,#usbOwn,.wanAct,#ulAbsent{display:none!important}' +
      '#pfTable th:nth-child(7),#pfTable td:nth-child(7){display:none}' +
      'button[onclick^="act(\'/api/usb/flashmode\'"]{display:none!important}' +
      '#hdrFw{display:none}';
    document.head.appendChild(css);
    var hideCard = function (sel) {
      var e = document.querySelector(sel), c = e && e.closest ? e.closest('.card') : null;
      if (c) c.style.display = 'none';
    };
    hideCard('#fwFile');                                    // firmware upgrade
    hideCard('button[onclick^="act(\'/api/reboot\'"]');      // reboot / factory reset
    hideCard('#usbLive');                                   // the connected USB host
    var m = document.getElementById('dirtyMsg');
    if (m) m.textContent = 'Unsaved changes. Save them to use them for flashing.';
    var b = document.querySelector('#saveBar .btn.pri');
    if (b) b.textContent = 'Save';
    // the parent page knows the saved settings as soon as the editor is open
    notifyParent();
  }

  // ---------------------------------------------------------------- banner
  function banner() {
    if (PROV) { provisionUi(); return; }
    var css = document.createElement('style');
    css.textContent =
      '#demoBar{display:flex;flex-wrap:wrap;align-items:center;gap:8px 14px;padding:8px 16px;background:#fff4d6;color:#4a3800;' +
      'border-bottom:1px solid #e9d28f;font:13px/1.4 system-ui,-apple-system,Segoe UI,Roboto,sans-serif}' +
      '#demoBar b{font-weight:600}#demoBar .sp{flex:1}#demoBar select,#demoBar button{font:inherit;padding:3px 8px;border-radius:5px;' +
      'border:1px solid #c9b267;background:#fffaf0;color:#4a3800;cursor:pointer}' +
      '#demoBar a{color:#5b4300}' +
      '@media (prefers-color-scheme:dark){#demoBar{background:#2e2610;color:#f1dfa6;border-color:#5a4a1c}' +
      '#demoBar select,#demoBar button{background:#3a3015;color:#f1dfa6;border-color:#6b5a26}#demoBar a{color:#f1dfa6}}';
    document.head.appendChild(css);
    var d = document.createElement('div');
    d.id = 'demoBar';
    d.innerHTML = '<span><b>Demo</b> — the real HaLowRouter web UI, talking to a simulated router in your browser. ' +
      'Nothing is sent anywhere; settings stay in this browser.</span><span class="sp"></span>' +
      '<label>Board <select id="demoBoard"><option value="rc32">Heltec RC32 (base unit)</option>' +
      '<option value="rc32-phone">Heltec RC32 on a phone (USB uplink)</option>' +
      '<option value="xiao">Seeed XIAO (USB HaLow adapter)</option></select></label>' +
      '<button type="button" id="demoReset">Reset demo</button>' +
      '<a href="https://github.com/oshri-almog/HaLowRouter">Project on GitHub</a>';
    document.body.insertBefore(d, document.body.firstChild);
    var sel = d.querySelector('#demoBoard');
    sel.value = st.board === 'rc32' && st.world === 'phone' ? 'rc32-phone' : st.board;
    // value "rc32-phone": the RC32 board in the "phone" world (hlr-config.js sampleConfig)
    var restart = function (v) {
      window.onbeforeunload = null;
      fresh(v === 'xiao' ? 'xiao' : 'rc32', v === 'rc32-phone' ? 'phone' : '');
      location.hash = ''; location.reload();
    };
    sel.onchange = function () { restart(sel.value); };
    d.querySelector('#demoReset').onclick = function () { if (confirm('Reset the demo to its starting settings?')) restart(sel.value); };

    // On a phone the UI's menu drawer is fixed just under its 46 px header; the banner pushes
    // the header down, so keep the drawer's top at the header's bottom edge instead.
    var mq = window.matchMedia('(max-width:760px)');
    var fitNav = function () {
      var nav = document.getElementById('nav'), hdr = document.querySelector('header');
      if (!nav || !hdr) return;
      nav.style.top = mq.matches ? Math.max(0, hdr.getBoundingClientRect().bottom) + 'px' : '';
    };
    window.addEventListener('scroll', fitNav, { passive: true });
    window.addEventListener('resize', fitNav);
    document.addEventListener('click', fitNav, true);
    fitNav();
  }

  // ---------------------------------------------------------------- start
  st = load();
  if (PROV && st && st.board !== PROV_BOARD) st = null;   // a settings draft belongs to one board
  if (!st || !HLR.status) fresh(PROV ? PROV_BOARD : st && st.board || 'rc32');
  checkBoot();
  if (document.body) banner(); else document.addEventListener('DOMContentLoaded', banner);
})();
