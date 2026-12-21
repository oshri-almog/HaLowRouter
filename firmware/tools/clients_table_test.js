#!/usr/bin/env node
/*
 * Unit tests of the Clients & Leases page's pure functions in firmware/web/index.html:
 * the hostname check that makes .lan links, the All devices sort (IPs by octets, numbers, text
 * case-insensitively, blanks last) and filter (excluded values, contains search) and the network
 * map layout (topo: tree order, a link loop, pseudo parents) and the rows built from /api/clients (devRows:
 * parents from the unit records, a mesh point's own mesh links) and the link status (lnk: both signal sides
 * and the ping on the map, values that change without rebuilding it, older firmware drawn as before) and the units'
 * details on the map (interface icons with their role and state, battery, GPS and uptime in value slots).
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
  line(/^const MC=/), block(/^function lnk\(/), block(/^function topo\(/), block(/^function devRows\(/), line(/^function dur\(/),
  block(/^const MI=/), block(/^const IFL=/), block(/^function detVals\(/), line(/^const IFS=/), block(/^function detSvg\(/)].join('\n') +
  '\nthis.T={HOST_RE,hostLink,ipNum,cmpV,sortRows,rowOk,lnk,topo,devRows,detVals};';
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

ok('link status', () => {
  const U = (name, parent, mac, self, x) => Object.assign({ name, parent, mac, ip: '', fw: '1.3.0', self: !!self, age_s: self ? 0 : 3 }, x || {});
  const D = (unit, iface, mac, host, kind, x) => Object.assign({ unit, iface, mac, host, kind: kind || 'client', ip: '10.0.0.9', rssi: null, noise: null, state: null, aid: null, dhcp: false, active: true, last_seen_s: 1, lease_s: null }, x || {});
  const by = rows => Object.fromEntries(rows.map(r => [r.host || r.mac, r]));
  const up = (r, t, l, a) => ({ up_rssi: r, up_rtt_ms: t, up_loss: l, up_age_s: a });
  // base (this unit) with a healthy HaLow child dd60, a weak one xiao that lost every ping, a phone and dd60's camera
  const k = { self: 'base', units: [U('base', '', 'aa', 1), U('dd60', 'base', 'bb', 0, up(-61, 4, 0, 3)), U('xiao', 'base', 'cc', 0, up(-82, null, 100, 2))],
    devices: [D('base', 'halow', 'bb', 'dd60', 'router', { rssi: -58, rtt_ms: 6, loss: 0 }), D('base', 'halow', 'cc', 'xiao', 'router', { rssi: -79, rtt_ms: null, loss: 100 }),
      D('base', 'wifi', 'ee', 'phone', 0, { rssi: -41, rtt_ms: 5, loss: 0 }), D('dd60', 'eth', 'ff', 'camera', 0, { rtt_ms: 1, loss: 20 })] };
  let { rows } = T.devRows(k, [], false, 'eth'), r = by(rows);
  assert.deepStrictEqual([r.dd60.lr, r.dd60.ra, r.dd60.rtt, r.dd60.loss], [-61, -58, 4, 0], 'dd60: own reading / the AP\'s, its own ping first');
  assert.deepStrictEqual([...r.dd60.pg].map(p => [...p]), [['dd60', 'base', 4, 0, 3], ['base', 'dd60', 6, 0, null]]);
  assert.deepStrictEqual([r.phone.lr, r.phone.ra, r.phone.rtt], [null, -41, 5]);
  assert.strictEqual(r.base.lk, false, 'the top unit sent no up_* fields');
  const L = T.lnk(r.dd60);
  assert.deepStrictEqual([L.s, L.q, L.c], ['-61/-58 dBm', '4 ms', '']);
  assert.ok(L.tip.includes('Signal -61/-58 dBm: dd60 hears base at -61, base hears dd60 at -58'), L.tip);
  assert.ok(L.tip.includes('Ping from dd60 to base: 4 ms, 0% loss, 3 s ago') && L.tip.includes('Ping from base to dd60: 6 ms, 0% loss'), L.tip);
  assert.deepStrictEqual([T.lnk(r.xiao).q, T.lnk(r.xiao).c], ['no reply', 'bad']);
  assert.deepStrictEqual([T.lnk(r.camera).t, T.lnk(r.camera).c], ['1 ms · 20% loss', 'warn']);
  assert.strictEqual(T.lnk(r.base), null);
  // an end device: one value, the AP's reading of it, bare
  assert.deepStrictEqual([T.lnk(r.phone).s, T.lnk(r.phone).t], ['-41 dBm', '-41 dBm · 5 ms']);
  assert.ok(T.lnk(r.phone).tip.startsWith('Signal: base hears phone at -41 dBm\n'),T.lnk(r.phone).tip);
  let t = T.topo(rows);
  assert.ok(t.svg.includes('>HaLow<tspan class="lq" data-v="s"> · -61/-58 dBm</tspan>'), 'signal after the connection name');
  assert.ok(t.svg.includes('data-v="q">4 ms<') && t.svg.includes('<g class="lk bad"') && t.svg.includes('>no reply<'));
  assert.ok(t.svg.includes('data-v="t">-41 dBm · 5 ms<'), 'an end device: the fourth line of its box');
  assert.ok(t.svg.includes('class="s lq warn"'), 'lost pings colour the camera\'s line');
  assert.strictEqual((t.svg.match(/data-rk=/g) || []).length, rows.length, 'links carry no data-rk');
  assert.ok(t.svg.includes('>Ethernet<'), 'the WAN link label');
  assert.ok(t.lv.length > 0 && !t.key.includes('dBm') && !t.key.includes('lk bad'), 'the key leaves the values out');
  // box heights: the Internet box and the units as without link status, end devices one line taller
  const hOf = name => { const m = t.svg.match(new RegExp('<rect width="\\d+" height="(\\d+)" rx="6"/><text x="8" y="15" class="b">' + name + '<')); assert.ok(m, name); return +m[1]; };
  assert.deepStrictEqual(['Internet', 'base', 'dd60', 'phone', 'camera'].map(hOf), [46, 46, 46, 58, 58]);
  assert.ok(!/<text[^>]*class="b">Internet<\/text>(?:(?!<\/g>).)*data-v="t"/.test(t.svg), 'no fourth line in the Internet box');
  // only the values change: same key (patched in place), another map
  k.units[1].up_rssi = -63; k.units[1].up_rtt_ms = 9; k.units[2].up_loss = 20; k.units[2].up_rtt_ms = 41; k.devices[2].rtt_ms = 7;
  const t2 = T.topo(T.devRows(k, [], false, 'eth').rows);
  assert.strictEqual(t2.key, t.key);
  assert.ok(t2.svg !== t.svg && t2.svg.includes('-63/-58 dBm') && t2.svg.includes('41 ms · 20% loss') && t2.lv.length === t.lv.length);
  // a child that sends no reading of its own (older child firmware, or not known yet): the AP side keeps its slot
  const k3 = JSON.parse(JSON.stringify(k));
  k3.units[1].up_rssi = null;
  const r3 = by(T.devRows(k3, [], false, 'eth').rows), L3 = T.lnk(r3.dd60);
  assert.deepStrictEqual([r3.dd60.lr, r3.dd60.ra, L3.s, L3.t], [null, -58, '—/-58 dBm', '—/-58 dBm · 9 ms']);
  assert.ok(L3.tip.startsWith('Signal: base hears dd60 at -58 dBm\n'),L3.tip);
  const t3 = T.topo(T.devRows(k3, [], false, 'eth').rows);
  assert.ok(t3.svg.includes('>HaLow<tspan class="lq" data-v="s"> · —/-58 dBm</tspan>') && t3.key === t.key, 'the same map, patched');
  // older firmware: no link fields, the map is drawn as before (one-line labels, no slots), even with RSSI known
  const old = JSON.parse(JSON.stringify(k));
  old.units.forEach(u => ['up_rssi', 'up_rtt_ms', 'up_loss', 'up_age_s'].forEach(f => delete u[f]));
  old.devices.forEach(d => { delete d.rtt_ms; delete d.loss; });
  ({ rows } = T.devRows(old, [], false, 'eth'));
  assert.ok(rows.every(x => !x.lk && T.lnk(x) === null));
  t = T.topo(rows);
  assert.ok(!/class="lq|class="lk|data-l=|dBm/.test(t.svg) && t.key === t.svg && t.lv.length === 0);
  assert.ok(t.svg.includes('<text x="') && /y="\d+" style="fill:var\(--cH\)">HaLow<\/text>/.test(t.svg));
  // a mesh point: the parent's entry for it has the AP side; without one, its own mesh link (from /api/status peers)
  const m = { self: 'A', units: [U('BASE', '', '02:00:00:00:00:01'), U('A', 'BASE', '02:00:00:00:00:0a', 1, up(-50, 8, 0, 1))],
    devices: [D('BASE', 'halow', '02:00:00:00:00:0a', 'A', 'router', { rssi: -53, rtt_ms: 7, loss: 0 })] };
  const pr = [{ mac: '02:00:00:00:00:01', rssi: -51, rx_bytes: 1, tx_ok: 1, tx_fail: 0 }];
  r = by(T.devRows(m, pr, true, 'halow').rows);
  assert.deepStrictEqual([r.A.rssi, r.A.lr, r.A.ra, r.A.rtt, r.A.pg.length], [-53, -50, -53, 8, 2]);
  m.devices = [];
  r = by(T.devRows(m, pr, true, 'halow').rows);
  assert.deepStrictEqual([r.A.rssi, r.A.lr, r.A.ra, r.A.pg.length], [-51, -50, null, 1], 'its own reading is not the AP side');
  delete m.units[1].up_rssi;
  r = by(T.devRows(m, pr, true, 'halow').rows);
  assert.deepStrictEqual([r.A.lr, r.A.ra, T.lnk(r.A).s], [-51, null, '-51/— dBm'], 'no up_rssi: its peer reading, in the remote slot');
  assert.ok(T.lnk(r.A).tip.startsWith('Signal: A hears BASE at -51 dBm\n'),T.lnk(r.A).tip);
});

ok('unit details on the map', () => {
  const U = (name, parent, mac, self, x) => Object.assign({ name, parent, mac, ip: '', fw: '1.8.1', self: !!self, age_s: self ? 0 : 3 }, x || {});
  const det = { ifs: [['halow', 'ap', true], ['wifi', 'sta', false], ['usb', 'lan', true]], battery: 18, gps: { state: 'fix', sats: 7 }, uptime_s: 93784 };
  const k = { self: 'A', units: [U('A', '', '02:00:00:00:00:0a', 1, det), U('OLD', 'A', '02:00:00:00:00:0b')],
    devices: [{ mac: '02:00:00:00:00:0b', ip: '', iface: 'halow', host: 'OLD', rssi: null, noise: null, state: null, aid: null, unit: 'A', kind: 'router', dhcp: false, active: true, last_seen_s: 1, lease_s: null, local: true }] };
  const rows = T.devRows(k, [], false, 'eth').rows, by = Object.fromEntries(rows.map(r => [r.host, r]));
  assert.strictEqual(JSON.stringify(by.A.det), JSON.stringify({ ifs: det.ifs, bat: 18, gps: det.gps, up: 93784 }));
  assert.strictEqual(by.OLD.det, undefined, 'older firmware: no details');
  const v = T.detVals(by.A.det);
  assert.strictEqual([v.bt, v.bc, v.gp, v.gc, v.ut].join(), ['18%', 'warn', 'fix 7', '', '1d 2h'].join());
  assert.strictEqual(T.detVals({ ifs: [], bat: null, gps: null, up: 3720 }).ut, '1h 2m');
  assert.ok(/<title>A[^<]*\nInterfaces: /.test(T.topo(rows).svg), 'the tooltip keeps the name');
  assert.ok(v.tip.includes('Interfaces: HaLow access point, Wi-Fi client (down), USB LAN') && v.tip.includes('GPS: fix, 7 satellites'), v.tip);
  const t = T.topo(rows);
  assert.ok(t.svg.includes('<symbol id="mi-h"') && t.svg.includes('href="#mi-u"') && t.svg.includes('>AP<') && t.svg.includes('>STA<'));
  assert.ok(/<g class="dn"><use href="#mi-w"/.test(t.svg), 'a down interface is faded');
  assert.ok(t.svg.includes('>18%<') && t.svg.includes('>fix 7<') && !t.on, 'details without link status');
  assert.ok(!t.key.includes('18%') && !t.key.includes('1d 2h'), 'the key leaves the changing values out');
  // battery, GPS and uptime change: same key (patched in place)
  k.units[0] = U('A', '', '02:00:00:00:00:0a', 1, Object.assign({}, det, { battery: 17, uptime_s: 93844 }));
  const t2 = T.topo(T.devRows(k, [], false, 'eth').rows);
  assert.strictEqual(t2.key, t.key);
  assert.ok(t2.svg.includes('>17%<') && t2.svg.includes('Up 1d 2h 4m'));
  // four long roles: short labels, squeezed into the box
  const wide = T.topo(T.devRows({ self: 'A', units: [U('A', '', '', 1, { ifs: [['halow', 'gate', true], ['wifi', 'apsta', true], ['eth', 'wan', true], ['usb', 'lan', true]], uptime_s: 5 })], devices: [] }, [], false, 'eth').rows).svg;
  assert.ok(wide.includes('>GW<') && wide.includes('>A+S<') && !wide.includes('>AP+STA<'), 'short role labels when the row is too wide');
  // no unit sends details: drawn as before
  assert.ok(!T.topo(T.devRows({ self: 'A', units: [U('A', '', '', 1)], devices: [] }, [], false, 'eth').rows).svg.includes('<defs>'));
});

console.log('clients_table_test: ' + n + ' groups passed');
