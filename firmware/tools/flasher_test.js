// Tests for the web flasher's settings image (docs/flasher/flasher.js):
//   node firmware/tools/flasher_test.js [nvs-dump.bin]
// - NVS image: built, read back with every CRC checked, for small and multi-page settings.
// - CRC-32 matches zlib's crc32(data, 0xFFFFFFFF) on known vectors.
// - Settings patch: only what differs from the factory defaults, whole LAN blocks, no legacy
//   WAN keys, accepted by the JS port of the firmware's validation (hlr-config.js), per board.
// - With a dump of a real board's NVS partition (esptool read_flash 0x9000 0x5000), checks
//   that the reader finds the firmware's own "router"/"cfg" blob in it (format cross-check).
'use strict';
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const root = path.join(__dirname, '..', '..');
const F = require(path.join(root, 'docs', 'flasher', 'flasher.js'));
const ctx = { window: {}, console };
vm.createContext(ctx);
vm.runInContext(fs.readFileSync(path.join(root, 'docs', 'demo', 'hlr-config.js'), 'utf8'), ctx);
const HLR = ctx.window.HLR;

let fails = 0, n = 0;
function ok(cond, name, extra) {
  n++;
  if (!cond) { fails++; console.log('FAIL ' + name + (extra !== undefined ? ': ' + JSON.stringify(extra) : '')); }
}

// --- CRC, against python's zlib: crc32(b"123456789") = 0xCBF43926,
// crc32(b"123456789", 0xFFFFFFFF) = 0xD202D277, crc32(b"\xfe" + b"\xff"*19, 0xFFFFFFFF) = 0xB9BA2D84
ok(F.crc32(Buffer.from('123456789')) === 0xCBF43926, 'crc32 check value');
ok(F.crc32(new Uint8Array(0), 0xFFFFFFFF) === 0xFFFFFFFF, 'crc32 empty with start');
ok(F.crc32(Buffer.from('123456789'), 0xFFFFFFFF) === 0xD202D277, 'crc32 with start 0xFFFFFFFF');
ok(F.crc32(Uint8Array.from([0xFE].concat(Array(19).fill(0xFF))), 0xFFFFFFFF) === 0xB9BA2D84, 'crc32 header-like bytes');

// --- NVS round trip
function roundTrip(text, name) {
  const img = F.nvsImage(text);
  ok(img.length === 0x5000, name + ': size');
  const r = F.nvsRead(img);
  ok(r.errors.length === 0, name + ': CRCs', r.errors);
  ok(r.namespaces.router === 1, name + ': namespace router = 1', r.namespaces);
  const blob = r.blobs['1/cfg'];
  ok(blob && Buffer.from(blob).toString('utf8') === text, name + ': blob content', blob && blob.length);
  // the last page of all must stay empty (NVS needs a free page)
  const last = img.subarray(0x4000);
  ok(last.every(b => b === 0xFF), name + ': last page free');
  return r;
}
roundTrip('{"halow":{"region":"EU","channel":28,"bw":8}}', 'small');
roundTrip(JSON.stringify({ a: 'x'.repeat(3936 - 8) }), 'one page exactly');   // 3936 bytes fit page 0
const r2 = roundTrip(JSON.stringify({ a: 'y'.repeat(9000) }), 'multi page');
ok(r2.items.filter(i => i.type === 0x42).length >= 3, 'multi page: several chunks', r2.items.map(i => i.type));
roundTrip(JSON.stringify({ a: 'z'.repeat(15000) }), 'about 15 KB (4 pages; one stays free)');
let threw = false;
try { F.nvsImage(JSON.stringify({ a: 'z'.repeat(16400) })); } catch (e) { threw = true; }
ok(threw, 'over 16383 bytes refused');
ok(F.blankNvs().every(b => b === 0xFF), 'blank NVS is all 0xFF');

// --- settings patch per board
for (const [board, backend] of [['rc32', 'heltec'], ['xiao', 'morse']]) {
  const def = HLR.exportConfig(HLR.defaults(board, backend));
  ok(JSON.stringify(F.settingsPatch(HLR, board, backend, def)) === '{}', board + ': defaults give an empty patch');
  // edit through the same path the editor uses (applyConfig = POST /api/config)
  const edits = board === 'rc32'
    ? { halow: { mode: 'sta', region: 'EU', channel: 28, bw: 1, ssid: 'FarNet', pass: 'longpassword', tx_power_dbm: 15,
                 bases: ['AA:BB:CC:DD:EE:01', '', '', ''], fail_s: 60 },
        wifi: { ap_ssid: 'MyAP', ap_pass: 'apsecret1' }, eth: { mode: 'lan', lan: { dhcp_start: '192.168.110.120' } },
        sys: { admin_pass: 'newpass' } }
    : { halow: { region: 'AU', ssid: 'Base', pass: 'longpassword' }, usb: { offer_gateway: false } };
  const res = HLR.applyConfig(HLR.defaults(board, backend), JSON.stringify(edits), board, backend);
  ok(res.ok, board + ': sample edits valid', res.error);
  if (!res.ok) continue;
  const cfg = HLR.exportConfig(res.cfg);
  const p = F.settingsPatch(HLR, board, backend, cfg);
  ok(!('hostname' in (p.sys || {})), board + ': hostname (MAC-derived) not sent', p.sys);
  ok(!p.wan || !['dhcp', 'ip', 'mask', 'gw', 'dns1', 'dns2'].some(k => k in p.wan), board + ': no legacy WAN keys', p.wan);
  ok(F.checkPatch(HLR, board, backend, p) === '', board + ': patch passes the board checks', F.checkPatch(HLR, board, backend, p));
  // applying the patch to the defaults gives the edited config back
  const back = HLR.applyConfig(HLR.defaults(board, backend), JSON.stringify(p), board, backend);
  ok(back.ok && JSON.stringify(HLR.exportConfig(back.cfg)) === JSON.stringify(cfg), board + ': patch reproduces the settings');
  if (board === 'rc32') {
    ok(p.eth && p.eth.lan && p.eth.lan.ip && p.eth.lan.dhcp_end, 'rc32: a changed LAN goes whole', p.eth);
    ok(p.sys && p.sys.admin_pass === 'newpass', 'rc32: a changed admin password is sent');
    ok(JSON.stringify(p.halow.bases) === JSON.stringify(['AA:BB:CC:DD:EE:01', '', '', '']), 'rc32: arrays go whole', p.halow.bases);
    const lines = F.describe(p);
    ok(lines.some(l => l.key === 'halow.pass' && !/longpassword/.test(l.value)), 'rc32: passwords hidden in the summary', lines);
  }
}
// --- the USB LAN: the board's own subnet unless an address changed; pinned when a clash is possible
{
  const B = ['rc32', 'heltec'];
  const def = HLR.exportConfig(HLR.defaults(...B));
  const only = JSON.parse(JSON.stringify(def)); only.usb.lan.lease_min = 300;
  const p1 = F.settingsPatch(HLR, ...B, only);
  ok(JSON.stringify(p1) === '{"usb":{"lan":{"lease_min":300}}}', 'usb: a non-address change goes alone', p1);
  const rng = JSON.parse(JSON.stringify(def)); rng.usb.lan.dhcp_end = rng.usb.lan.dhcp_end.replace(/\.\d+$/, '.150');
  const p2 = F.settingsPatch(HLR, ...B, rng);
  ok(p2.usb && p2.usb.lan && p2.usb.lan.ip === def.usb.lan.ip && p2.usb.lan.dhcp_end.endsWith('.150'), 'usb: a changed range goes whole', p2);
  // an Ethernet LAN in the USB default range: valid for the sample board, but some boards' own
  // USB subnet would clash -> usb.lan pinned to what the editor validated
  const sampleThird = +def.usb.lan.ip.split('.')[2];
  const other = sampleThird === 200 ? 201 : 200;
  const res = HLR.applyConfig(HLR.defaults(...B), JSON.stringify({ eth: { mode: 'lan', lan: { ip: '192.168.' + other + '.1', mask: '255.255.255.0',
    dhcp_start: '192.168.' + other + '.100', dhcp_end: '192.168.' + other + '.199' } }, usb: { mode: 'lan' } }), ...B);
  ok(res.ok, 'usb: eth LAN in the USB range valid on the sample board', res.error);
  if (res.ok) {
    const cfg = HLR.exportConfig(res.cfg);
    const p = F.settingsPatch(HLR, ...B, cfg);
    ok(!(p.usb && p.usb.lan), 'usb: the plain patch leaves usb.lan out', p.usb);
    const s = F.usbSafe(HLR, ...B, p, cfg);
    ok(s.pinned && s.patch.usb.lan.ip === def.usb.lan.ip, 'usb: pinned to the validated subnet', s);
    ok(F.checkPatch(HLR, ...B, s.patch) === '', 'usb: the pinned patch is valid');
  }
  const plain = F.usbSafe(HLR, ...B, { halow: { ssid: 'x1' } }, def);
  ok(!plain.pinned, 'usb: no clash possible -> not pinned');
}

// a board's limits: XIAO regions are US/CA/AU, no Wi-Fi
ok(F.checkPatch(HLR, 'xiao', 'morse', { halow: { region: 'EU', channel: 28, bw: 1 } }) !== '', 'xiao: EU refused');
ok(F.checkPatch(HLR, 'xiao', 'morse', { wifi: { mode: 'ap' } }) !== '', 'xiao: Wi-Fi refused');
ok(F.checkPatch(HLR, 'rc32', 'heltec', { halow: { region: 'EU' } }) !== '', 'rc32: region without a valid channel refused');

// --- manifest
const vm0 = { name: 'HaLowRouter', version: '1.3.0', new_install_prompt_erase: true,
  builds: [{ chipFamily: 'ESP32-S3', parts: [{ path: '../bootloader.bin', offset: 0 }, { path: '../partitions.bin', offset: 32768 },
    { path: '../boot_app0.bin', offset: 57344 }, { path: 'firmware.bin', offset: 65536 }] }] };
const m = F.buildManifest(vm0, 'https://example.org/flasher/xiao/manifest.json', 'blob:https://example.org/abc', 'settings');
ok(m.new_install_prompt_erase === true, 'manifest: without the guard ESP Web Tools asks (box unticked) instead of erasing');
ok(vm0.new_install_prompt_erase === true, 'manifest: input not modified');
ok(m.builds[0].parts[0].path === 'https://example.org/flasher/bootloader.bin', 'manifest: absolute shared part', m.builds[0].parts[0]);
ok(m.builds[0].parts.map(p => p.offset).join() === '0,32768,36864,57344,65536', 'manifest: NVS part in offset order');

// --- the erase guard on a stand-in of ESP Web Tools' install dialog
const guardDone = (async () => {
  const seen = [];
  class Dlg { _startInstall(erase) { seen.push(erase); } }
  const ce = { whenDefined: () => Promise.resolve(), get: () => Dlg };
  ok(await F.guardErase(ce) === true && F.eraseGuarded(), 'guard: in place');
  new Dlg()._startInstall(true); new Dlg()._startInstall(false);
  ok(seen.join() === 'false,false', 'guard: an install never erases', seen);
  ok(await F.guardErase(ce) === true, 'guard: applying it twice is harmless');
  new Dlg()._startInstall(true);
  ok(seen.join() === 'false,false,false', 'guard: not stacked', seen);
  const m2 = F.buildManifest(vm0, 'https://example.org/flasher/xiao/manifest.json', null, '');
  ok(m2.new_install_prompt_erase === false, 'manifest: with the guard the erase question is skipped');
  ok(await F.guardErase({ whenDefined: () => Promise.resolve(), get: () => class {} }) === false && !F.eraseGuarded(),
     'guard: a dialog without _startInstall is reported');
})();

// --- a real board's NVS dump
const dump = process.argv[2];
if (dump) {
  const img = new Uint8Array(fs.readFileSync(dump));
  const r = F.nvsRead(img);
  ok(r.errors.length === 0, 'dump: CRCs', r.errors.slice(0, 5));
  const ns = r.namespaces.router;
  const blob = ns !== undefined && r.blobs[ns + '/cfg'];
  ok(!!blob, 'dump: router/cfg blob found', r.namespaces);
  if (blob) {
    let j = null;
    try { j = JSON.parse(Buffer.from(blob).toString('utf8')); } catch (e) {}
    ok(j && j.sys && j.halow, 'dump: the blob is the config JSON');
    console.log('dump: namespaces ' + JSON.stringify(r.namespaces) + ', cfg ' + blob.length + ' bytes, items ' + r.items.length);
  }
}

// --- RC32 HaLow license: checked before the install writes, fetched from Heltec when blank
// (made-up chip ID and license, in Heltec's result format)
const licDone = guardDone.then(async () => {
  const MAC = '66:55:44:33:22:11', ID = '112233445566';
  const HTML = '<table class="result"><tr><td>Type</td><td>id</td><td>license</td></tr><tr><td>ESP32</td><td>' + ID +
               '</td><td>0x01234567,0x89ABCDEF,0xDEADBEEF,0x0BADF00D</td><td>Chengdu</td></tr></table>';
  const WANT = [0x67, 0x45, 0x23, 0x01, 0xEF, 0xCD, 0xAB, 0x89, 0xEF, 0xBE, 0xAD, 0xDE, 0x0D, 0xF0, 0xAD, 0x0B];
  ok(F.chipIdFromMac(MAC.toUpperCase()) === ID, 'license: chip ID is the MAC reversed');
  const lic = F.parseLicense(HTML, ID);
  ok(lic && Array.from(lic).join() === WANT.join(), 'license: parsed little-endian', lic && Array.from(lic));
  ok(F.parseLicense(HTML, '665544332211') === null && F.parseLicense('<p>no result</p>', ID) === null, 'license: other ID / no row gives none');
  ok(F.licenseMissing(new Uint8Array(16).fill(0xFF)) && F.licenseMissing(new Uint8Array(16)) && !F.licenseMissing(lic), 'license: blank detection');
  const img = F.keyImage(lic);
  ok(img.length === 4096 && img[0] === 0x67 && img[15] === 0x0B && img[16] === 0xFF && img[4095] === 0xFF, 'license: key_data image');

  function loader(keyData) {
    const l = { chip: { CHIP_NAME: 'ESP32-S3', readMac: async () => MAC }, reads: 0, wrote: null,
                readFlash: async (a, n) => { l.reads++; return a === F.KEY_OFFSET && n === 16 ? keyData : null; },
                writeFlash: async function (o) { l.wrote = o.fileArray.map(f => f.address); return 'written'; } };
    return l;
  }
  async function install(keyData, { enabled = true, page = HTML, status = 200, chip } = {}) {
    const win = { fetch: null }, reports = [], posts = [];
    const fetch = async (url, o) => { posts.push({ url, o }); if (status === 0) throw new Error('offline'); return { ok: status === 200, status, text: async () => page }; };
    ok(F.hookLicense(win, { enabled: () => enabled, report: r => reports.push(r), fetch }) && F.licenseHooked(), 'license: hook set');
    const l = loader(keyData);
    if (chip) l.chip.CHIP_NAME = chip;
    win.esploader = l;   // what ESP Web Tools' flash() does
    ok(win.esploader === l, 'license: the hook keeps the loader');
    const files = [{ address: 0x10000, data: new Uint8Array(4) }];
    const res = await win.esploader.writeFlash({ fileArray: files });
    return { l, reports, posts, files, res };
  }
  let r = await install(new Uint8Array(16).fill(0xFF));
  ok(r.res === 'written' && r.l.wrote.join() === [0x10000, F.KEY_OFFSET].join(), 'license: blank board gets the license part', r.l.wrote);
  ok(r.reports.length === 1 && r.reports[0].state === 'added' && r.reports[0].chipId === ID, 'license: reported added', r.reports);
  ok(r.posts.length === 1 && r.posts[0].url === 'https://resource.heltec.cn/search' && r.posts[0].o.method === 'POST' &&
     r.posts[0].o.body.indexOf('theId=' + ID) === 0, 'license: Heltec queried by chip ID', r.posts.map(p => p.o.body));
  ok(Array.from(r.files[1].data.slice(0, 16)).join() === WANT.join(), 'license: the written bytes');
  r = await install(lic);
  ok(r.l.wrote.join() === '65536' && r.posts.length === 0 && r.reports[0].state === 'present', 'license: one on the board is left alone');
  r = await install(new Uint8Array(16).fill(0xFF), { page: '<p>nothing</p>' });
  ok(r.l.wrote.join() === '65536' && r.reports[0].state === 'not_found' && r.reports[0].chipId === ID, 'license: not at Heltec: installs anyway, reported');
  r = await install(new Uint8Array(16).fill(0xFF), { status: 0 });
  ok(r.res === 'written' && r.reports[0].state === 'failed' && /offline/.test(r.reports[0].error), 'license: offline: installs anyway, reported', r.reports);
  r = await install(new Uint8Array(16).fill(0xFF), { status: 500 });
  ok(r.reports[0].state === 'failed' && /500/.test(r.reports[0].error), 'license: HTTP error reported');
  r = await install(new Uint8Array(16).fill(0xFF), { enabled: false });
  ok(r.l.reads === 0 && r.posts.length === 0 && r.reports.length === 0, 'license: not checked for a XIAO image');
  r = await install(new Uint8Array(16).fill(0xFF), { chip: 'ESP32-C3' });
  ok(r.l.reads === 0, 'license: not checked on another chip');
});

licDone.then(() => {
  console.log((fails ? 'FAILED ' : 'ok ') + (n - fails) + '/' + n);
  process.exit(fails ? 1 : 0);
});
