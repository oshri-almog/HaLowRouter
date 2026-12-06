#!/usr/bin/env node
/*
 * Unit tests of the Clients & Leases page's pure functions in firmware/web/index.html:
 * the hostname check that makes .lan links, the All devices sort (IPs by octets, numbers, text
 * case-insensitively, blanks last) and filter (excluded values, contains search) and the network
 * map layout (topo: tree order, a link loop, pseudo parents) and the rows built from /api/clients (devRows:
 * parents from the unit records, a mesh point's own mesh links).
 *
 *     node firmware/tools/clients_table_test.js
 *
 * The functions are cut out of index.html by name and run in a sandbox; it exits 1 on a failure.
 */
'use strict';
const fs = require('fs'), path = require('path'), vm = require('vm'), assert = require('assert');
const html = fs.readFileSync(path.join(__dirname, '..', 'web', 'index.html'), 'utf8').replace(/\r\n/g, '\n');
const src = html.split('\n');
const line = re => { const l = src.find(s => re.test(s)); if (!l) throw new Error('not in index.html: ' + re); return l; };
// a definition from its first line up to (not including) the next top-level definition
function block(re) {
  const i = src.findIndex(s => re.test(s));
  if (i < 0) throw new Error('not in index.html: ' + re);
  let j = i + 1;
  while (j < src.length && /^ /.test(src[j])) j++;
  return src.slice(i, j).join('\n');
}
const code = [line(/^const esc=/), line(/^const ifName=/), line(/^const HOST_RE=/), line(/^function hostLink\(/),
  line(/^function ipNum\(/), block(/^function cmpV\(/), line(/^function sortRows\(/), line(/^function rowOk\(/),
  line(/^const MC=/), block(/^function topo\(/), block(/^function devRows\(/)].join('\n') +
  '\nthis.T={HOST_RE,hostLink,ipNum,cmpV,sortRows,rowOk,topo,devRows};';
const ctx = {};
vm.createContext(ctx);
vm.runInContext(code, ctx);
const T = ctx.T;
let n = 0;
const ok = (name, f) => { f(); n++; };

ok('hostnames', () => {
  ['nas', 'halow-router-dd60', 'A1', 'x'.repeat(63)].forEach(h => assert.ok(T.HOST_RE.test(h), h));
  ['', '-a', 'a-', 'a.b', 'a b', '<script>', 'a"b', 'x'.repeat(64), 'évé', 'a/b'].forEach(h => assert.ok(!T.HOST_RE.test(h), h));
  assert.strictEqual(T.hostLink('nas'), '<a href="http://nas.lan/" target="_blank" rel="noopener">nas</a>');
  assert.strictEqual(T.hostLink('<b>x</b>'), '&lt;b&gt;x&lt;/b&gt;');
  assert.strictEqual(T.hostLink('a" onclick="x'), 'a&quot; onclick=&quot;x');
});

ok('ip sort', () => {
  assert.strictEqual(T.ipNum('192.168.1.10'), 3232235786);
  assert.strictEqual(T.ipNum('1.2.3'), null);
  const c = { k: 'ip', t: 'ip', s: r => r.ip };
  const rows = ['192.168.4.100', '', '10.0.0.2', '192.168.4.20', '192.168.150.1', 'junk'].map(ip => ({ ip }));
  assert.deepStrictEqual(T.sortRows(rows, c, 1).map(r => r.ip), ['10.0.0.2', '192.168.4.20', '192.168.4.100', '192.168.150.1', '', 'junk']);
  assert.deepStrictEqual(T.sortRows(rows, c, -1).map(r => r.ip).slice(0, 4), ['192.168.150.1', '192.168.4.100', '192.168.4.20', '10.0.0.2']);
  assert.deepStrictEqual(T.sortRows(rows, c, -1).slice(4).map(r => r.ip).sort(), ['', 'junk']);   // blanks stay last
});

ok('number and text sort', () => {
  const num = { k: 'rssi', t: 'num', s: r => r.v };
  assert.deepStrictEqual(T.sortRows([{ v: -41 }, { v: null }, { v: -63 }, { v: 0 }], num, 1).map(r => r.v), [-63, -41, 0, null]);
  assert.deepStrictEqual(T.sortRows([{ v: -41 }, { v: null }, { v: -63 }], num, -1).map(r => r.v), [-41, -63, null]);
  const txt = { k: 'host', s: r => r.v };
  assert.deepStrictEqual(T.sortRows(['nas', 'Camera', '', 'alpha', 'node10', 'node9'].map(v => ({ v })), txt, 1).map(r => r.v),
    ['alpha', 'Camera', 'nas', 'node9', 'node10', '']);
  const mac = { k: 'mac', t: 'mac', s: r => r.v };
  assert.deepStrictEqual(T.sortRows(['de:64:00', 'DA:64:0C', '02:1a:7d'].map(v => ({ v })), mac, 1).map(r => r.v), ['02:1a:7d', 'DA:64:0C', 'de:64:00']);
  // hex, not decimal: 9A sorts after 10
  assert.deepStrictEqual(T.sortRows(['AE:01', '9a:01', '10:01', '3C:01', '02:01', '', '7A:01'].map(v => ({ v })), mac, 1).map(r => r.v),
    ['02:01', '10:01', '3C:01', '7A:01', '9a:01', 'AE:01', '']);
  assert.ok(T.cmpV('9A:00', '10:00', 'mac') > 0 && T.cmpV('ab', 'AB', 'mac') === 0);
  assert.strictEqual(T.sortRows([1, 2], undefined, 1).length, 2);
});

ok('filter', () => {
  const cols = [{ k: 'host', f: r => r.host }, { k: 'conn', f: r => r.conn }];
  const rows = [{ host: 'nas', conn: 'Ethernet' }, { host: 'phone', conn: 'Wi-Fi 2.4 GHz' }, { host: '', conn: 'Ethernet' }];
  const run = F => rows.filter(r => T.rowOk(r, cols, F)).map(r => r.host);
  assert.deepStrictEqual(run({}), ['nas', 'phone', '']);
  assert.deepStrictEqual(run({ conn: { ex: new Set(['Ethernet']), q: '' } }), ['phone']);
  assert.deepStrictEqual(run({ host: { ex: new Set(['']), q: '' } }), ['nas', 'phone']);
  assert.deepStrictEqual(run({ host: { ex: new Set(), q: 'PH' } }), ['phone']);
  assert.deepStrictEqual(run({ host: { ex: new Set(), q: 'a' }, conn: { ex: new Set(['Wi-Fi 2.4 GHz']), q: '' } }), ['nas']);
});

ok('network map', () => {
  const R = (host, u, thru, conn, extra) => Object.assign({ rk: (u ? 'u:' : 'd:') + host, u, router: u, host, thru, conn, ip: '10.0.0.' + host.length }, extra || {});
  const rows = [R('base', true, '', 'Ethernet', { self: true }), R('dd60', true, 'base', 'HaLow'), R('xiao', true, 'base', 'HaLow'),
    R('a1b2', true, 'dd60', 'Ethernet'), R('phone', false, 'base', 'Wi-Fi 2.4 GHz'), R('camera', false, 'dd60', 'Ethernet'),
    R('pc', false, 'xiao', 'USB'), R('lost', false, 'ghost', 'Ethernet'), R('<x>', false, 'a1b2', 'Wi-Fi 2.4 GHz'),
    R('l1', true, 'l2', 'Ethernet'), R('l2', true, 'l1', 'Ethernet')];
  const t = T.topo(rows);
  assert.deepStrictEqual([...t.ord].map(r => r.host), ['base', 'phone', 'dd60', 'camera', 'a1b2', '<x>', 'xiao', 'pc', 'lost', 'l1', 'l2']);
  assert.ok(/^<svg width="\d+" height="\d+"/.test(t.svg));
  assert.ok(!t.svg.includes('<x>') && t.svg.includes('&lt;x&gt;'), 'names are escaped');
  assert.ok(t.svg.includes('>ghost<'), 'unknown parent drawn');
  assert.ok(t.svg.includes('>Internet<') && t.svg.includes('>Ethernet<'), 'Internet node and the WAN link label');
  assert.strictEqual((t.svg.match(/data-rk=/g) || []).length, rows.length, 'every row has a box');
  assert.ok(T.topo([]).svg.startsWith('<svg'));
});

ok('rows from /api/clients', () => {
  const U = (name, parent, mac, self) => ({ name, parent, mac, ip: '', fw: '1.3.0', self: !!self, age_s: self ? 0 : 3 });
  const D = (unit, iface, mac, host, kind, x) => Object.assign({ unit, iface, mac, host, kind: kind || 'client', ip: '', rssi: null, noise: null, state: null, aid: null, dhcp: false, active: true, last_seen_s: 1, lease_s: null }, x || {});
  const P = (mac, rssi) => ({ mac, rssi, rx_bytes: 1000, tx_ok: 10, tx_fail: 0 });
  const by = rows => Object.fromEntries(rows.map(r => [r.host || r.mac, r]));
  // mesh: gate BASE, mesh points A (this unit) and B both under BASE and hearing each other, X under A
  const k = { self: 'A', units: [U('BASE', '', '02:00:00:00:00:01'), U('A', 'BASE', '02:00:00:00:00:0a', 1), U('B', 'BASE', '02:00:00:00:00:0b'), U('X', 'A', '02:00:00:00:00:0c')],
    devices: [D('A', 'eth', '3c:00:00:00:00:01', 'nas')] };
  const peers = [P('02:00:00:00:00:01', -50), P('02:00:00:00:00:0b', -58), P('02:00:00:00:00:0c', -61)];
  let { rows } = T.devRows(k, peers, true, 'halow'), r = by(rows);
  assert.deepStrictEqual([...rows].map(x => x.host), ['BASE', 'A', 'B', 'X', 'nas'], 'router links are not leaves');
  assert.strictEqual(r.B.thru, 'BASE'); assert.strictEqual(r.X.thru, 'A'); assert.strictEqual(r.A.thru, 'BASE'); assert.strictEqual(r.BASE.thru, '');
  assert.strictEqual(r.A.conn, 'HaLow mesh', 'this unit\'s uplink: own mesh link to its parent');
  assert.strictEqual(r.A.rssi, -50); assert.strictEqual(r.A.mac, '02:00:00:00:00:0a', 'own MAC, not the parent\'s');
  assert.strictEqual(r.B.rssi, undefined, 'B\'s link stats are A-B, not B-BASE');
  assert.strictEqual(r.nas.thru, 'A'); assert.ok(r.nas.me);
  const t = T.topo(rows);
  assert.deepStrictEqual([...t.ord].map(x => x.host), ['BASE', 'A', 'nas', 'X', 'B']);
  // A's parent X is also A's peer: no loop
  k.units = [U('X', '', '02:00:00:00:00:0c'), U('A', 'X', '02:00:00:00:00:0a', 1)];
  ({ rows } = T.devRows(k, peers.slice(2), true, 'halow')); r = by(rows);
  assert.strictEqual(r.X.thru, ''); assert.strictEqual(r.A.thru, 'X'); assert.strictEqual(r.A.rssi, -61);
  assert.ok(T.topo(rows).svg.includes('>Internet<'));
  // no entry for the link and not a peer: the method comes from the WAN
  k.units = [U('BASE', '', ''), U('A', 'BASE', '', 1)];
  ({ rows } = T.devRows(k, [], false, 'halow')); r = by(rows);
  assert.strictEqual(r.A.conn, 'HaLow'); assert.strictEqual(r.A.thru, 'BASE'); assert.strictEqual(r.BASE.conn, '');
  assert.strictEqual(by(T.devRows(k, [], false, 'wifi').rows).A.conn, 'Wi-Fi 2.4 GHz');
  // registry: the BASE's station entry for a remote is merged into the remote's row, another unit's stale entry is dropped
  k.self = 'BASE'; k.units = [U('BASE', '', '', 1), U('R', 'BASE', 'aa:00:00:00:00:01')];
  k.devices = [D('BASE', 'halow', 'aa:00:00:00:00:01', 'R', 'router', { rssi: -44, aid: 3 }), D('Q', 'halow', 'aa:00:00:00:00:01', 'R', 'router')];
  ({ rows } = T.devRows(k, [], false, 'eth')); r = by(rows);
  assert.deepStrictEqual([...rows].map(x => x.host), ['BASE', 'R']);
  assert.strictEqual(r.R.rssi, -44); assert.strictEqual(r.R.conn, 'HaLow'); assert.strictEqual(r.R.thru, 'BASE'); assert.strictEqual(r.BASE.conn, 'Ethernet');
});

console.log('clients_table_test: ' + n + ' groups passed');
