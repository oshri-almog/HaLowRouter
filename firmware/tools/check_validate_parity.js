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
 * It also checks the demo's status of a HaLow client that lists BASEs (docs/demo/hlr-status.js) has every
 * halow.base path in tests/halow_base_keys.json (the keys the web UI reads; hil.py checks the firmware
 * and mock_server.py --multibase its model against the same file), and that one without BASEs has no
 * halow.base.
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
process.exit(bad || kbad ? 1 : 0);
