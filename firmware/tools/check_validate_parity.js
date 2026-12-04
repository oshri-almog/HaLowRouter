#!/usr/bin/env node
/*
 * Validation parity between the firmware and the web demo's port of it.
 *
 *     node firmware/tools/check_validate_parity.js
 *
 * tests/validate_cases.json lists the configs hil.py's g_validate / g_validate_morse send to real
 * units, each with a piece of the error the firmware must answer: [name, patch, needle,
 * {"board", "backend"}?]. This applies every patch through docs/demo/hlr-config.js (configParse +
 * validate, as POST /api/config) and checks the demo rejects it with the same text. It exits 1 on
 * a mismatch, so a validation rule changed in config.cpp but not in hlr-config.js (or the other
 * way round, once the bench has run the case) is caught without hardware.
 *
 * The patch goes on top of the config of the unit the case runs on. An untagged case is for the
 * bench BASE (rc32, Heltec backend), whose running config several cases depend on: Ethernet off
 * (no hat fitted), a Wi-Fi AP + client uplink with a static address. Tagged cases run on factory
 * defaults of that board / backend, as g_validate_morse sends them to a unit as it is.
 */
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const ROOT = path.resolve(__dirname, '..', '..');
const ctx = { window: {} };
vm.createContext(ctx);
vm.runInContext(fs.readFileSync(path.join(ROOT, 'docs', 'demo', 'hlr-config.js'), 'utf8'), ctx,
                { filename: 'hlr-config.js' });
const HLR = ctx.window.HLR;

// The bench BASE: Wi-Fi client uplink with a static address (its upstream has no working DHCP).
const BENCH_BASE = {
  eth: { mode: 'off' },
  wifi: { mode: 'apsta', sta_ssid: 'bench-uplink', sta_pass: 'bench-pass' },
  wan: { dhcp: false, ip: '192.168.8.250', mask: '255.255.255.0', gw: '192.168.8.1' },
};

function baseFor(board, backend) {
  const def = HLR.defaults(board, backend);
  if (board !== 'rc32' || backend !== 'heltec') return def;
  const r = HLR.applyConfig(def, JSON.stringify(BENCH_BASE), board, backend);
  if (!r.ok) throw new Error('the bench BASE config is rejected: ' + r.error);
  return r.cfg;
}

const cases = JSON.parse(fs.readFileSync(path.join(ROOT, 'firmware', 'tests', 'validate_cases.json'), 'utf8'));
const bases = {};
let bad = 0;
for (const c of cases) {
  const [name, patch, needle] = c;
  const tag = Object.assign({ board: 'rc32', backend: 'heltec' }, c[3] || {});
  const key = tag.board + '/' + tag.backend;
  if (!bases[key]) bases[key] = baseFor(tag.board, tag.backend);
  const r = HLR.applyConfig(bases[key], JSON.stringify(patch), tag.board, tag.backend);
  const ok = !r.ok && r.error.toLowerCase().includes(needle.toLowerCase());
  if (!ok) {
    bad++;
    console.log(`MISMATCH [${key}] ${name}: expected an error containing "${needle}", got ` +
                (r.ok ? 'accepted' : `"${r.error}"`));
  }
}
console.log(`validate parity: ${cases.length - bad}/${cases.length} cases match`);
process.exit(bad ? 1 : 0);
