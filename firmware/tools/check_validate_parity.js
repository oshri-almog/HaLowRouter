#!/usr/bin/env node
/*
 * Validation parity between the firmware and the web demo's port of it.
 *
 *     node firmware/tools/check_validate_parity.js
 *
 * tests/validate_cases.json lists the configs hil.py's g_validate / g_validate_morse and its
 * multibase group send to real units: [name, patch, needle, {"board", "backend", "unit", "via"}?].
 * needle is a piece of the error the firmware must answer, or null for a config it must accept,
 * which only a via "check" case may have (serial `config check` never saves). This applies every
 * patch through docs/demo/hlr-config.js (configParse + validate, as POST /api/config and `config
 * check`) and checks the demo rejects it with the same text, or accepts it. It exits 1 on a
 * mismatch or a malformed case, so a validation rule changed in config.cpp but not in
 * hlr-config.js (or the other way round, once the bench has run the case) is caught without
 * hardware.
 *
 * The patch goes on top of the config of the unit the case runs on:
 *   board, backend  rc32 and heltec unless tagged. "*" stands for each of rc32/heltec, rc32/morse
 *                   and xiao/morse, and the case must match on every one of them.
 *   unit "base"     (the default) on rc32/heltec the bench BASE, whose running config several cases
 *                   depend on: Ethernet off (no hat fitted), a Wi-Fi AP + client uplink with a
 *                   static address. Elsewhere the factory defaults of that board / backend, as
 *                   g_validate_morse sends cases to a unit as it is.
 *   unit "remote"   a HaLow client with one uplink: on rc32/heltec the factory defaults with
 *                   Ethernet as a LAN and HaLow as a station, elsewhere the factory defaults
 *                   (already such a client).
 *   via             "http" (the default: POST ?apply=0, or `config set`) or "check" (`config check`).
 *                   Both parse and validate the same way, so it does not change the verdict here.
 *
 * Then the migration checks M1-M8 (several gateways on one mesh): what the demo's parse makes of a
 * 1.2.0 document without the F3 keys (tests/config_v120_rc32.json, the 1.2.0 export of the rc32/heltec
 * factory defaults), saved or posted, and of partial patches: the pre-F3 rule and the demote rule.
 *
 * It also checks the demo's status of a HaLow client that lists BASEs (docs/demo/hlr-status.js) has every
 * halow.base path in tests/halow_base_keys.json (the keys the web UI reads; hil.py checks the firmware
 * and mock_server.py --multibase its model against the same file), and that one without BASEs has no
 * halow.base.
 *
 * And that the demo's per-unit USB LAN default (HLR.usbDefaultThird, 192.168.N.0/24) gives the
 * MAC -> N values config.cpp lists next to configUsbThirdForMac (and the fixed ones below), that its
 * factory defaults use it, and that HLR.status reports it as usb.lan_default on every build.
 */
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..', '..');
const ctx = { window: {} };
vm.createContext(ctx);
for (const f of ['hlr-config.js', 'hlr-status.js'])
  vm.runInContext(fs.readFileSync(path.join(ROOT, 'docs', 'demo', f), 'utf8'), ctx, { filename: f });
const HLR = ctx.window.HLR;

// The builds a "*" stands for, and the tags a case may carry with their values, the default first
// (hil.py's VALIDATE_VARIANTS and VALIDATE_TAGS)
const VARIANTS = [['rc32', 'heltec'], ['rc32', 'morse'], ['xiao', 'morse']];
const TAGS = { board: ['rc32', 'xiao', '*'], backend: ['heltec', 'morse', '*'], unit: ['base', 'remote'],
               via: ['http', 'check'] };

// The bench BASE: Wi-Fi client uplink with a static address (its upstream has no working DHCP).
const BENCH_BASE = {
  eth: { mode: 'off' },
  wifi: { mode: 'apsta', sta_ssid: 'bench-uplink', sta_pass: 'bench-pass' },
  wan: { dhcp: false, ip: '192.168.8.250', mask: '255.255.255.0', gw: '192.168.8.1' },
};
// A remote on rc32/heltec: the HaLow client is its one uplink (the Wi-Fi AP stays as by default).
const REMOTE = { eth: { mode: 'lan' }, halow: { mode: 'sta' } };

function baseFor(board, backend, unit) {
  const def = HLR.defaults(board, backend);
  if (board !== 'rc32' || backend !== 'heltec') return def;
  const r = HLR.applyConfig(def, JSON.stringify(unit === 'remote' ? REMOTE : BENCH_BASE), board, backend);
  if (!r.ok) throw new Error(`the ${unit === 'remote' ? 'remote' : 'bench BASE'} config is rejected: ` + r.error);
  return r.cfg;
}

const isObj = (v) => v !== null && typeof v === 'object' && !Array.isArray(v);

// A case's tags with the defaults filled in, or {err} when hil.py's validate_cases() would refuse it
function tagsOf(c) {
  if (!Array.isArray(c) || (c.length !== 3 && c.length !== 4) || typeof c[0] !== 'string' || !isObj(c[1]) ||
      (c[2] !== null && typeof c[2] !== 'string') || (c.length === 4 && !isObj(c[3])))
    return { err: 'is not [name, patch, needle, tag?]' };
  const t = {};
  for (const k of Object.keys(TAGS)) t[k] = TAGS[k][0];
  for (const [k, v] of Object.entries(c[3] || {})) {
    const l = String(v).toLowerCase();
    if (!Object.prototype.hasOwnProperty.call(TAGS, k) || !TAGS[k].includes(l)) return { err: `has the tag ${k}: ${JSON.stringify(v)}` };
    t[k] = l;
  }
  if (c[2] === null && t.via !== 'check') return { err: 'has a null needle (must accept) without via "check"' };
  return { t };
}

// The builds ([board, backend]) a case is for
function variantsOf(t) {
  return VARIANTS.filter(([b, k]) => (t.board === '*' || t.board === b) && (t.backend === '*' || t.backend === k));
}

const cases = JSON.parse(fs.readFileSync(path.join(ROOT, 'firmware', 'tests', 'validate_cases.json'), 'utf8'));
const bases = {}, runs = {};
let bad = 0;
for (const c of cases) {
  const { t, err } = tagsOf(c);
  const builds = t ? variantsOf(t) : [];
  if (err || !builds.length) {
    bad++;
    console.log(`BAD CASE ${JSON.stringify(c).slice(0, 100)}: ${err || 'is for no build'}`);
    continue;
  }
  const [name, patch, needle] = c;
  let ok = true;
  for (const [board, backend] of builds) {
    const key = `${t.unit} ${board}/${backend}`;
    if (!bases[key]) bases[key] = baseFor(board, backend, t.unit);
    runs[key] = (runs[key] || 0) + 1;
    const r = HLR.applyConfig(bases[key], JSON.stringify(patch), board, backend);
    if (needle === null ? r.ok : !r.ok && r.error.toLowerCase().includes(needle.toLowerCase())) continue;
    ok = false;
    console.log(`MISMATCH [${key}] ${name}: expected ` + (needle === null ? 'it to be accepted' : `an error containing "${needle}"`) +
                ', got ' + (r.ok ? 'accepted' : `"${r.error}"`));
  }
  if (!ok) bad++;
}
console.log(`validate parity: ${cases.length - bad}/${cases.length} cases match (` +
            Object.keys(runs).map((k) => `${k}: ${runs[k]}`).join(', ') + ')');

// Migration checks (several gateways on one mesh): the pre-F3 rule (a whole document without the F3
// keys gets their defaults) and the demote rule (a mesh point whose document does not mention
// mesh_select is never refused for it). Every document turns the Wi-Fi client and Ethernet WAN off, so
// HaLow is the only uplink.
const V120 = JSON.parse(fs.readFileSync(path.join(ROOT, 'firmware', 'tests', 'config_v120_rc32.json'), 'utf8'));
function v120(halow, sys, pf) {
  const d = JSON.parse(JSON.stringify(V120));
  Object.assign(d.halow, halow);
  Object.assign(d.sys, sys || {});
  d.wifi.mode = 'ap';
  d.eth.mode = 'off';
  if (pf) d.port_forwards = pf;
  return d;
}
function gw(k) {
  const lo = 100 + 25 * (k - 1);
  return { halow: { mode: 'mesh_gw', mesh_gw_id: k, mesh_prio: 5, lan: { ip: `192.168.150.${k}`, mask: '255.255.255.0', dhcp: true,
           dhcp_start: `192.168.150.${lo}`, dhcp_end: `192.168.150.${lo + 24}`, nat: true } }, sys: { dns_proxy: true } };
}
function applied(base, patch) {
  const r = HLR.applyConfig(base, JSON.stringify(patch), 'rc32', 'heltec');
  if (!r.ok) throw new Error(`${JSON.stringify(patch).slice(0, 80)} is rejected: ${r.error}`);
  return r.cfg;
}
let mbad = 0;
const BENCH = baseFor('rc32', 'heltec', 'base');
const FWD = [{ enabled: true, name: 'x', proto: 'udp', ext_port: 5357, ip: '192.168.4.50', port: 5357 }];
const MIG = [
  ['M1 a 1.2 saved mesh point with the DNS proxy follows', () => HLR.loadSavedConfig(v120({ mode: 'mesh_point' }, { dns_proxy: true }), 'rc32', 'heltec'),
   (r) => r.cfg.halow.mesh_select === 'auto' && r.warning === ''],
  ['M2 a 1.2 saved mesh point without the DNS proxy does not', () => HLR.loadSavedConfig(v120({ mode: 'mesh_point' }, { dns_proxy: false }), 'rc32', 'heltec'),
   (r) => r.cfg.halow.mesh_select === 'off' && r.warning === ''],
  ['M3 a 1.2 saved mesh point with a UDP 5357 forward does not', () => HLR.loadSavedConfig(v120({ mode: 'mesh_point' }, { dns_proxy: true }, FWD), 'rc32', 'heltec'),
   (r) => r.cfg.halow.mesh_select === 'off' && r.warning === ''],
  ['M4 a 1.2 classic mesh gateway backup restored onto gateway 2', () => HLR.applyConfig(applied(BENCH, gw(2)), JSON.stringify(v120({ mode: 'mesh_gw' })), 'rc32', 'heltec'),
   (r) => r.ok && r.cfg.halow.mesh_gw_id === 0 && r.cfg.halow.mesh_prio === 5 && r.cfg.halow.mesh_failback_s === 60 && r.cfg.halow.fail_s === 40],
  ['M5 a 1.2 mesh point backup without the DNS proxy', () => HLR.applyConfig(BENCH, JSON.stringify(v120({ mode: 'mesh_point' }, { dns_proxy: false })), 'rc32', 'heltec'),
   (r) => r.ok && r.cfg.halow.mesh_select === 'off'],
  ['M6 the DNS proxy turned off on a following point', () => HLR.applyConfig(applied(BENCH, { halow: { mode: 'mesh_point', mesh_select: 'auto' }, wifi: { mode: 'ap' } }),
   JSON.stringify({ sys: { dns_proxy: false } }), 'rc32', 'heltec'), (r) => r.ok && r.cfg.halow.mesh_select === 'off'],
  ['M7 a partial patch keeps the gateway number', () => HLR.applyConfig(applied(BENCH, gw(2)), JSON.stringify({ halow: { mode: 'mesh_gw' } }), 'rc32', 'heltec'),
   (r) => r.ok && r.cfg.halow.mesh_gw_id === 2],
  ['M8 a partial patch keeps the gateway choice', () => HLR.applyConfig(applied(BENCH, { halow: { mode: 'mesh_point', mesh_select: 2 }, wifi: { mode: 'ap' } }),
   JSON.stringify({ halow: { mesh_failback_s: 30 } }), 'rc32', 'heltec'), (r) => r.ok && r.cfg.halow.mesh_select === '2'],
];
for (const [name, run, want] of MIG) {
  let r, good;
  try { r = run(); good = want(r); } catch (e) { r = { error: String(e.message || e) }; good = false; }
  if (good) continue;
  mbad++;
  const h = (r && r.cfg && r.cfg.halow) || {};
  console.log(`MIGRATION ${name}: got ` + JSON.stringify({ ok: r.ok, error: r.error, warning: r.warning, mesh_select: h.mesh_select,
              mesh_gw_id: h.mesh_gw_id, mesh_prio: h.mesh_prio, mesh_failback_s: h.mesh_failback_s, fail_s: h.fail_s }));
}
console.log(`migration: ${MIG.length - mbad}/${MIG.length} checks match`);

// hil.py _mb_path: true / false whether the path is in o, null when an empty array hides it
function keyPath(o, p) {
  let objs = [o];
  for (const part of p.split('.')) {
    const arr = part.endsWith('[]'), key = arr ? part.slice(0, -2) : part, nxt = [];
    for (const x of objs) {
      if (!isObj(x) || !(key in x)) return false;
      if (arr) {
        if (!Array.isArray(x[key])) return false;
        nxt.push(...x[key]);
      } else nxt.push(x[key]);
    }
    if (arr && !nxt.length) return null;
    objs = nxt;
  }
  return true;
}
const kj = JSON.parse(fs.readFileSync(path.join(ROOT, 'firmware', 'tests', 'halow_base_keys.json'), 'utf8'));
const keys = Array.isArray(kj) ? kj : kj.paths || [];
// a listed BASE that is not on the air and one empty row: both kinds of candidate, on every build
const MB = { halow: { bases: ['02:00:5E:00:00:01', '', '', ''], base_names: ['Field', '', '', ''] } };
let kbad = 0;
for (const [board, backend] of VARIANTS) {
  const rem = baseFor(board, backend, 'remote');
  const r = HLR.applyConfig(rem, JSON.stringify(MB), board, backend);
  if (!r.ok) { kbad++; console.log(`KEYS [${board}/${backend}] the multibase config is rejected: ${r.error}`); continue; }
  for (const rt of [{ uptimeS: 3600, tick: 7 }, { uptimeS: 3600, tick: 7, basePin: '02:00:5E:00:00:01', baseMoveAt: 3590 }]) {
    const b = (HLR.status(r.cfg, board, rt).halow || {}).base;
    const miss = keys.filter((k) => keyPath(b, k) !== true);
    if (miss.length) { kbad++; console.log(`KEYS [${board}/${backend}] HLR.status halow.base lacks ${miss.join(', ')}`); }
  }
  if ((HLR.status(rem, board, { uptimeS: 3600 }).halow || {}).base) { kbad++; console.log(`KEYS [${board}/${backend}] halow.base without BASEs`); }
}
console.log(`status keys: ${keys.length} halow.base paths of tests/halow_base_keys.json ` +
            (kbad ? `missing in ${kbad} case(s)` : `in HLR.status on ${VARIANTS.length} builds`));
// USB LAN default per unit: N = 170 + FNV-1a 32(factory MAC) % 80, 178 -> 179 (config.cpp configUsbThirdForMac)
const USB_N = [['2A:84:85:9D:DD:C4', 222], ['2A:84:85:6A:5E:10', 200], ['02:00:00:00:00:01', 198],
               ['AA:BB:CC:DD:EE:FF', 228], ['00:00:00:00:00:00', 183], ['02:00:00:00:00:6D', 179]];   // 6D hashes to 178
const ccpp = fs.readFileSync(path.join(ROOT, 'firmware', 'HaLowRouter', 'config.cpp'), 'utf8');
const cExp = [...ccpp.matchAll(/([0-9A-F]{2}(?::[0-9A-F]{2}){5}) -> (\d+)/g)].map((m) => [m[1], Number(m[2])]);
let ubad = 0;
if (cExp.length < 3) { ubad++; console.log(`USB config.cpp lists ${cExp.length} MAC -> N expectations (want 3 or more)`); }
for (const [mac, n] of USB_N.concat(cExp)) {
  const got = HLR.usbDefaultThird(mac);
  if (got !== n) { ubad++; console.log(`USB usbDefaultThird(${mac}) = ${got}, expected ${n}`); }
}
for (const [board, backend] of VARIANTS) {
  const want = '192.168.' + HLR.usbDefaultThird(HLR.sampleMac(board)) + '.1';
  const def = HLR.defaults(board, backend);
  if (def.usb.lan.ip !== want) { ubad++; console.log(`USB [${board}/${backend}] default usb.lan.ip ${def.usb.lan.ip}, expected ${want}`); }
  const st = HLR.status(def, board, { uptimeS: 3600 }).usb || {};
  if (st.lan_default !== want) { ubad++; console.log(`USB [${board}/${backend}] status usb.lan_default ${st.lan_default}, expected ${want}`); }
}
console.log(`usb subnet: ${USB_N.length + cExp.length} MAC -> N checks (${cExp.length} from config.cpp), defaults and ` +
            `status on ${VARIANTS.length} builds ` + (ubad ? `FAILED in ${ubad} case(s)` : 'match'));
process.exit(bad || kbad || mbad || ubad ? 1 : 0);
