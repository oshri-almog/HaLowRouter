// HaLowRouter web flasher: settings written together with the firmware.
//
// The page lets the user pick the hardware, edit the settings in the real web UI (demo/ in
// provisioning mode) and flash. The settings go to the board as an NVS partition image at
// 0x9000, the place the firmware keeps them (Preferences namespace "router", key "cfg", the
// config JSON as a blob: config.cpp configLoad / saveConfig). Only the keys that differ from
// the factory defaults are written: the firmware parses the saved JSON on top of its own
// defaults at boot, so each board keeps its MAC-derived hostname, Wi-Fi AP name and USB subnet.
//
// Never a full-chip erase: an RC32 keeps its Heltec HaLow license in flash (key_data at
// 0x7D0000), and erasing it stops the HaLow driver for good. "Factory settings" writes an
// empty NVS partition instead (all 0xFF: NVS treats it as blank).
// ESP Web Tools erases the whole chip on every install of a board without Improv Serial (ours)
// unless the manifest says new_install_prompt_erase: true, and then only when the user ticks
// "Erase device". guardErase() makes its install dialog never erase (its _startInstall(erase) is
// the one place that sets the flag); while that guard is in place the manifest skips the question,
// otherwise it asks, with the box unticked.
// An RC32 whose license was erased anyway (another tool, or this page before the guard) gets it
// back on install: hookLicense() fetches it from Heltec's site by chip ID and writes it too.
//
// Works in the browser (window.HLRFlash) and in Node (module.exports) for the tests in
// firmware/tools/flasher_test.js.
(function (root) {
  'use strict';

  var NVS_OFFSET = 0x9000, NVS_SIZE = 0x5000, PAGE = 4096, ENTRIES = 126, ENTRY = 32;
  var NS_NAME = 'router', KEY_CFG = 'cfg';
  var MAX_CFG = 16383;   // configLoad accepts 0 < len < 16384

  // ------------------------------------------------------------------ CRC-32
  // zlib.crc32(data, 0xFFFFFFFF), as ESP-IDF's nvs_partition_gen.py computes it (and the
  // firmware's esp_rom_crc32_le(0xffffffff, ...) checks).
  var TABLE = (function () {
    var t = new Uint32Array(256);
    for (var n = 0; n < 256; n++) {
      var c = n;
      for (var k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320 ^ (c >>> 1) : c >>> 1;
      t[n] = c >>> 0;
    }
    return t;
  })();
  function crc32(bytes, start) {   // zlib semantics: crc32(data, start)
    var c = (~(start === undefined ? 0 : start)) >>> 0;
    for (var i = 0; i < bytes.length; i++) c = TABLE[(c ^ bytes[i]) & 0xFF] ^ (c >>> 8);
    return (~c) >>> 0;
  }
  function u32(b, o, v) { b[o] = v & 0xFF; b[o + 1] = (v >>> 8) & 0xFF; b[o + 2] = (v >>> 16) & 0xFF; b[o + 3] = (v >>> 24) & 0xFF; }
  function rd32(b, o) { return (b[o] | (b[o + 1] << 8) | (b[o + 2] << 16) | (b[o + 3] << 24)) >>> 0; }

  // ------------------------------------------------------------------ NVS image (format v2)
  // Page: 32-byte header (state, sequence, version 0xFE, CRC of bytes 4..27), a 32-byte entry
  // state bitmap (2 bits per entry: 3 empty, 2 written), then 126 entries of 32 bytes:
  // namespace index, type, span, chunk index, CRC (of bytes 0..3 and 8..31), 16-byte key, 8 data
  // bytes. A blob is one or more BLOB_DATA chunks (header entry + data entries) and a BLOB_IDX.
  var ST_ACTIVE = 0xFFFFFFFE, ST_FULL = 0xFFFFFFFC, T_U8 = 0x01, T_BLOB_DATA = 0x42, T_BLOB_IDX = 0x48;

  function utf8(s) {
    if (typeof TextEncoder !== 'undefined') return new TextEncoder().encode(s);
    return Uint8Array.from(Buffer.from(s, 'utf8'));
  }

  function nvsImage(cfgText) {
    var data = utf8(cfgText);
    if (!data.length || data.length > MAX_CFG) throw new Error('settings too large for the board (' + data.length + ' bytes)');
    var img = new Uint8Array(NVS_SIZE).fill(0xFF);
    var pages = NVS_SIZE / PAGE;
    var page = 0, slot = 0;
    var used = [0];   // pages started

    function base(p) { return p * PAGE; }
    function markWritten(p, i) {   // entry state bitmap: 0b11 -> 0b10
      var o = base(p) + 32 + (i >> 2);
      img[o] &= ~(1 << ((i & 3) * 2)) & 0xFF;
    }
    function nextPage() {
      page++;
      slot = 0;
      if (page >= pages - 1) throw new Error('settings too large for the NVS partition');   // one page stays free for NVS
      used.push(page);
    }
    function entry(ns, type, span, chunk, key, data8) {
      var o = base(page) + 64 + slot * ENTRY;
      var e = new Uint8Array(ENTRY).fill(0xFF);
      e[0] = ns; e[1] = type; e[2] = span; e[3] = chunk;
      var k = utf8(key);
      for (var i = 0; i < 16; i++) e[8 + i] = i < k.length ? k[i] : 0;
      for (var j = 0; j < 8; j++) e[24 + j] = data8[j];
      var crcIn = new Uint8Array(28);
      crcIn.set(e.subarray(0, 4), 0);
      crcIn.set(e.subarray(8, 32), 4);
      u32(e, 4, crc32(crcIn, 0xFFFFFFFF));
      img.set(e, o);
      markWritten(page, slot);
      slot++;
    }
    function rawEntries(bytes) {   // data entries after a BLOB_DATA header
      for (var off = 0; off < bytes.length; off += ENTRY) {
        var o = base(page) + 64 + slot * ENTRY;
        img.set(bytes.subarray(off, Math.min(bytes.length, off + ENTRY)), o);   // the tail stays 0xFF
        markWritten(page, slot);
        slot++;
      }
    }

    // the namespace: index 1 for "router"
    entry(0, T_U8, 1, 0xFF, NS_NAME, [1, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]);

    // blob chunks, each within one page; the index entry after the last chunk
    var pos = 0, chunks = 0;
    while (pos < data.length) {
      var free = ENTRIES - slot - 1;   // entries left after this chunk's header
      if (free < 1) { nextPage(); continue; }
      var take = Math.min(data.length - pos, free * ENTRY);
      var chunk = data.subarray(pos, pos + take);
      var c = crc32(chunk, 0xFFFFFFFF);
      entry(1, T_BLOB_DATA, 1 + Math.ceil(take / ENTRY), chunks, KEY_CFG,
            [take & 0xFF, (take >>> 8) & 0xFF, 0xFF, 0xFF, c & 0xFF, (c >>> 8) & 0xFF, (c >>> 16) & 0xFF, (c >>> 24) & 0xFF]);
      rawEntries(chunk);
      pos += take;
      chunks++;
    }
    if (slot >= ENTRIES) nextPage();
    var n = data.length;
    entry(1, T_BLOB_IDX, 1, 0xFF, KEY_CFG, [n & 0xFF, (n >>> 8) & 0xFF, (n >>> 16) & 0xFF, (n >>> 24) & 0xFF, chunks, 0, 0xFF, 0xFF]);

    // page headers: the last page written is the active one
    used.forEach(function (p, i) {
      var o = base(p);
      u32(img, o, i === used.length - 1 ? ST_ACTIVE : ST_FULL);
      u32(img, o + 4, i);   // sequence number
      img[o + 8] = 0xFE;    // format version 2
      u32(img, o + 28, crc32(img.subarray(o + 4, o + 28), 0xFFFFFFFF));
    });
    return img;
  }

  function blankNvs() { return new Uint8Array(NVS_SIZE).fill(0xFF); }

  // Reads the items of an NVS image (tests, and a check on what the page built): checks every
  // CRC and returns {namespaces: {name: index}, blobs: {"ns/key": Uint8Array}, items: [...]}.
  function nvsRead(img) {
    var out = { namespaces: {}, blobs: {}, items: [], errors: [] };
    var chunks = {};
    var pageList = [];
    for (var p = 0; p * PAGE < img.length; p++) {
      var o = p * PAGE, st = rd32(img, o);
      if (st === 0xFFFFFFFF) continue;
      if (crc32(img.subarray(o + 4, o + 28), 0xFFFFFFFF) !== rd32(img, o + 28)) out.errors.push('page ' + p + ': header CRC');
      pageList.push({ p: p, seq: rd32(img, o + 4), state: st, version: img[o + 8] });
    }
    pageList.sort(function (a, b) { return a.seq - b.seq; });
    pageList.forEach(function (pg) {
      var o = pg.p * PAGE;
      for (var i = 0; i < ENTRIES;) {
        var stb = (img[o + 32 + (i >> 2)] >> ((i & 3) * 2)) & 3;
        if (stb !== 2) { i++; continue; }   // empty or erased
        var e = img.subarray(o + 64 + i * ENTRY, o + 64 + (i + 1) * ENTRY);
        var crcIn = new Uint8Array(28);
        crcIn.set(e.subarray(0, 4), 0);
        crcIn.set(e.subarray(8, 32), 4);
        if (crc32(crcIn, 0xFFFFFFFF) !== rd32(e, 4)) out.errors.push('page ' + pg.p + ' entry ' + i + ': CRC');
        var key = '';
        for (var k = 8; k < 24 && e[k]; k++) key += String.fromCharCode(e[k]);
        var ns = e[0], type = e[1], span = e[2] || 1, chunk = e[3];
        var item = { page: pg.p, entry: i, ns: ns, type: type, span: span, chunk: chunk, key: key };
        if (ns === 0 && type === T_U8) out.namespaces[key] = e[24];
        if (type === T_BLOB_DATA) {
          var size = e[24] | (e[25] << 8);
          var d = new Uint8Array(size);
          for (var b = 0; b < size; b++) d[b] = img[o + 64 + (i + 1) * ENTRY + b];
          if (crc32(d, 0xFFFFFFFF) !== rd32(e, 28)) out.errors.push(key + ' chunk ' + chunk + ': data CRC');
          chunks[ns + '/' + key + '/' + chunk] = d;
          item.size = size;
        }
        if (type === T_BLOB_IDX) {
          var total = rd32(e, 24), count = e[28], start = e[29], parts = [], len = 0;
          for (var c = 0; c < count; c++) {
            var part = chunks[ns + '/' + key + '/' + (start + c)];
            if (!part) { out.errors.push(key + ': chunk ' + (start + c) + ' missing'); part = new Uint8Array(0); }
            parts.push(part);
            len += part.length;
          }
          if (len !== total) out.errors.push(key + ': size ' + len + ' != ' + total);
          var all = new Uint8Array(len), at = 0;
          parts.forEach(function (x) { all.set(x, at); at += x.length; });
          out.blobs[ns + '/' + key] = all;
          item.size = total;
        }
        out.items.push(item);
        i += span;
      }
    });
    return out;
  }

  // ------------------------------------------------------------------ settings diff
  // Blocks written whole when anything in them changed: a LAN or an uplink's addressing is one
  // decision (a changed DHCP range must come with its subnet, not land on the board's own).
  // usb.lan is special (below): its default subnet comes from each board's MAC.
  var WHOLE = { 'eth.lan': 1, 'wifi.lan': 1, 'halow.lan': 1,
                'wan.ifs.eth': 1, 'wan.ifs.wifi': 1, 'wan.ifs.halow': 1 };
  var LAN_ADDR = ['ip', 'mask', 'dhcp_start', 'dhcp_end'];
  // The old single-WAN keys mirror the primary uplink's wan.ifs entry: never sent (the firmware
  // refuses a document where they disagree with wan.ifs).
  var LEGACY_WAN = { dhcp: 1, ip: 1, mask: 1, gw: 1, dns1: 1, dns2: 1 };

  function same(a, b) { return JSON.stringify(a) === JSON.stringify(b); }

  function diff(def, cur, path) {
    var out = {}, any = false;
    Object.keys(cur).forEach(function (k) {
      var p = path ? path + '.' + k : k;
      if (path === 'wan' && LEGACY_WAN[k]) return;
      var a = def ? def[k] : undefined, b = cur[k];
      if (same(a, b)) return;
      if (b && typeof b === 'object' && !Array.isArray(b) && a && typeof a === 'object' && !Array.isArray(a) && !WHOLE[p]) {
        var d = diff(a, b, p);
        if (d) { out[k] = d; any = true; }
      } else {
        out[k] = b;
        any = true;
      }
    });
    return any ? out : null;
  }

  // The keys to write for `cfg` (an exported config) on `board`/`backend`: what differs from
  // the factory defaults. {} when nothing does.
  function settingsPatch(HLR, board, backend, cfg) {
    var def = HLR.exportConfig(HLR.defaults(board, backend));
    var p = diff(def, cfg, '') || {};
    // a document with halow.mesh_peers but no mesh_* keys reads as a pre-1.3 backup, whose
    // mesh-gateway keys the firmware resets: send them along
    if (p.halow && p.halow.mesh_peers) {
      ['mesh_gw_id', 'mesh_prio', 'mesh_select', 'mesh_failback_s', 'fail_s'].forEach(function (k) {
        if (cfg.halow[k] !== undefined && p.halow[k] === undefined) p.halow[k] = cfg.halow[k];
      });
    }
    // The USB LAN: the board's own subnet stays unless an address was changed. A changed address
    // (or DHCP range, which belongs to the subnet the editor showed) writes the block whole.
    if (p.usb && p.usb.lan && LAN_ADDR.some(function (k) { return k in p.usb.lan; }))
      p.usb.lan = JSON.parse(JSON.stringify(cfg.usb.lan));
    return p;
  }

  // Every USB subnet a board can have by default: 192.168.N.0/24, N = 170 + FNV-1a(MAC) % 80,
  // never 178 (config.cpp configUsbThirdForMac, hlr-config.js usbDefaultThird).
  var USB_THIRDS = (function () { var t = []; for (var n = 170; n < 250; n++) if (n !== 178) t.push(n); return t; })();

  // The editor validates against one sample board's USB subnet; the real board has its own. When
  // the patch would be refused on a board with another default USB subnet (a LAN or a static
  // address in that range), write the USB LAN the editor validated, so every board gets settings
  // that load. {patch, pinned: true when usb.lan was added}.
  var usbCache = {};
  function usbSafe(HLR, board, backend, patch, cfg) {
    if (patch.usb && patch.usb.lan) return { patch: patch, pinned: false };
    var text = JSON.stringify(patch), key = board + '|' + backend + '|' + text;
    if (!(key in usbCache)) {
      if (Object.keys(usbCache).length > 50) usbCache = {};
      var def = HLR.exportConfig(HLR.defaults(board, backend)), bad = false;
      for (var i = 0; i < USB_THIRDS.length && !bad; i++) {
        var n = '192.168.' + USB_THIRDS[i] + '.';
        var base = JSON.parse(JSON.stringify(def));
        base.usb.lan.ip = n + '1';
        base.usb.lan.dhcp_start = n + '100';
        base.usb.lan.dhcp_end = n + '199';
        var r = HLR.applyConfig(base, text, board, backend);
        if (!r.ok) bad = true;
      }
      usbCache[key] = bad;
    }
    if (!usbCache[key]) return { patch: patch, pinned: false };
    var p = JSON.parse(text);
    p.usb = p.usb || {};
    p.usb.lan = JSON.parse(JSON.stringify(cfg.usb.lan));
    return { patch: p, pinned: true };
  }

  // Checks a patch as the board will: posted onto the factory defaults (configSaveJson rules),
  // and loaded as a saved config at boot (configLoad: no repair needed). '' when fine.
  function checkPatch(HLR, board, backend, patch) {
    var text = JSON.stringify(patch);
    if (text.length > MAX_CFG) return 'the settings are too large (' + text.length + ' bytes)';
    var r = HLR.applyConfig(HLR.defaults(board, backend), text, board, backend);
    if (!r.ok) return r.error || 'invalid settings';
    var l = HLR.loadSavedConfig(text, board, backend);
    if (l.warning) return l.warning;
    return '';
  }

  // Readable lines for the summary: "halow.region: EU" (passwords shown as dots).
  var SECRET = /(^|\.)(admin_pass|ap_pass|sta_pass|pass)$/;
  function describe(patch) {
    var lines = [];
    (function walk(o, path) {
      Object.keys(o).forEach(function (k) {
        var p = path ? path + '.' + k : k, v = o[k];
        if (v && typeof v === 'object' && !Array.isArray(v)) return walk(v, p);
        var s;
        if (SECRET.test(p)) s = v ? '•'.repeat(Math.min(12, String(v).length)) : '(none: open network)';
        else if (Array.isArray(v)) s = JSON.stringify(v);
        else s = String(v);
        lines.push({ key: p, value: s });
      });
    })(patch, '');
    return lines;
  }

  // ------------------------------------------------------------------ ESP Web Tools erase guard
  // Patches ESP Web Tools' install dialog (ewt-install-dialog, 10.4.0) so an install never erases
  // the chip. ce: the customElements registry (a stand-in in the tests). Returns a promise of
  // whether the guard is in place.
  var guarded = false;
  function guardErase(ce) {
    ce = ce || (typeof customElements !== 'undefined' ? customElements : null);
    if (!ce) return Promise.resolve(false);
    return ce.whenDefined('ewt-install-dialog').then(function () {
      var C = ce.get('ewt-install-dialog'), p = C && C.prototype;
      if (!p || typeof p._startInstall !== 'function') return (guarded = false);
      if (!p.__hlrNoErase) {
        var start = p._startInstall;
        p._startInstall = function () { return start.call(this, false); };
        p.__hlrNoErase = true;
      }
      return (guarded = true);
    });
  }

  // ------------------------------------------------------------------ RC32 HaLow license
  // The Heltec HaLow library halts at boot ("Please provide a correct license!") when key_data
  // holds no license, before Wi-Fi, HaLow or the USB network start. Heltec publishes each board's
  // license by chip ID (the MAC, bytes reversed) at resource.heltec.cn/search, which answers
  // cross-origin form posts. On flash the license is 4 words, little-endian, at 0x7D0000.
  //
  // hookLicense() catches the loader ESP Web Tools makes for each install (its flash() sets
  // window.esploader before connecting) and wraps its writeFlash: when the board's key_data is
  // blank, the license is fetched and written with the firmware. A license already there is
  // never touched.
  var KEY_OFFSET = 0x7D0000, KEY_LEN = 16, HELTEC_SEARCH = 'https://resource.heltec.cn/search';

  function chipIdFromMac(mac) { return String(mac).toLowerCase().split(':').reverse().join(''); }

  function licenseMissing(b) {   // erased (FF) or zeroed
    var ff = true, zero = true;
    for (var i = 0; i < KEY_LEN; i++) { if (b[i] !== 0xFF) ff = false; if (b[i] !== 0) zero = false; }
    return ff || zero;
  }

  // Heltec's result row: <td>112233445566</td><td>0x01234567,0x89ABCDEF,0xDEADBEEF,0x0BADF00D</td> (made up)
  function parseLicense(html, chipId) {
    var w = '\\s*0x([0-9a-f]{8})\\s*';
    var m = new RegExp('<td>\\s*' + chipId + '\\s*</td>\\s*<td>' + [w, w, w, w].join(','), 'i').exec(html);
    if (!m) return null;
    var lic = new Uint8Array(KEY_LEN);
    for (var k = 0; k < 4; k++) u32(lic, 4 * k, parseInt(m[k + 1], 16));
    return lic;
  }

  function keyImage(lic) { var b = new Uint8Array(PAGE).fill(0xFF); b.set(lic, 0); return b; }

  function fetchLicense(chipId, fetchFn) {
    return fetchFn(HELTEC_SEARCH, {   // a form post: no CORS preflight
      method: 'POST',
      headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
      body: 'theId=' + encodeURIComponent(chipId) + '&select_sure=Confirm'
    }).then(function (r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.text();
    }).then(function (html) { return parseLicense(html, chipId); });
  }

  // Before the install writes: check key_data, add the fetched license to the parts if it's blank.
  // opts: enabled() (an RC32 image is being installed), report({state, chipId, error}), fetch.
  // states: present, added, not_found, failed. Never stops the install.
  function ensureLicense(loader, files, opts) {
    var chipId = null;
    if (files.some(function (f) { return f.address === KEY_OFFSET; })) return Promise.resolve();
    return loader.readFlash(KEY_OFFSET, KEY_LEN).then(function (cur) {
      if (!licenseMissing(cur)) return opts.report({ state: 'present' });
      return loader.chip.readMac(loader).then(function (mac) {
        chipId = chipIdFromMac(mac);
        return fetchLicense(chipId, opts.fetch);
      }).then(function (lic) {
        if (!lic) return opts.report({ state: 'not_found', chipId: chipId });
        files.push({ data: keyImage(lic), address: KEY_OFFSET });
        opts.report({ state: 'added', chipId: chipId });
      });
    }).catch(function (e) {
      opts.report({ state: 'failed', chipId: chipId, error: e && e.message || String(e) });
    });
  }

  function wrapLoader(loader, opts) {
    if (!loader || typeof loader.writeFlash !== 'function' || loader.__hlrLicense) return;
    var write = loader.writeFlash;
    loader.__hlrLicense = true;
    loader.writeFlash = function (o) {
      var self = this, args = arguments;
      var s3 = loader.chip && /ESP32-S3/i.test(loader.chip.CHIP_NAME || '');
      var check = opts.enabled() && s3 && o && o.fileArray ? ensureLicense(loader, o.fileArray, opts) : Promise.resolve();
      return check.then(function () { return write.apply(self, args); });
    };
  }

  var licenseHooked = false;
  function hookLicense(win, opts) {
    var d = Object.getOwnPropertyDescriptor(win, 'esploader');
    if (d && !d.configurable) return (licenseHooked = false);
    opts = { enabled: opts.enabled, report: opts.report || function () {}, fetch: opts.fetch || win.fetch.bind(win) };
    var v = d ? d.value : undefined;
    Object.defineProperty(win, 'esploader', {
      configurable: true,
      get: function () { return v; },
      set: function (x) { v = x; wrapLoader(x, opts); }
    });
    return (licenseHooked = true);
  }

  // ------------------------------------------------------------------ ESP Web Tools manifest
  // The variant's manifest with absolute part URLs (a blob: manifest has no base for relative
  // ones), never a full-chip erase, and the NVS part when settings are written.
  function buildManifest(variantManifest, manifestUrl, nvsUrl, label) {
    var m = JSON.parse(JSON.stringify(variantManifest));
    // false would make ESP Web Tools erase without asking: only with the guard (which then
    // ignores the flag) is the question skipped
    m.new_install_prompt_erase = !guarded;
    m.new_install_improv_wait_time = 0;
    if (label) m.name = m.name + ' (' + label + ')';
    m.builds.forEach(function (b) {
      b.parts = b.parts.map(function (pt) { return { path: new URL(pt.path, manifestUrl).href, offset: pt.offset }; });
      if (nvsUrl) {
        b.parts.push({ path: nvsUrl, offset: NVS_OFFSET });
        b.parts.sort(function (x, y) { return x.offset - y.offset; });
      }
    });
    return m;
  }

  var api = { crc32: crc32, nvsImage: nvsImage, blankNvs: blankNvs, nvsRead: nvsRead, settingsPatch: settingsPatch, usbSafe: usbSafe,
              checkPatch: checkPatch, describe: describe, buildManifest: buildManifest, guardErase: guardErase,
              eraseGuarded: function () { return guarded; },
              hookLicense: hookLicense, licenseHooked: function () { return licenseHooked; },
              chipIdFromMac: chipIdFromMac, licenseMissing: licenseMissing, parseLicense: parseLicense,
              keyImage: keyImage, ensureLicense: ensureLicense, wrapLoader: wrapLoader, KEY_OFFSET: KEY_OFFSET,
              NVS_OFFSET: NVS_OFFSET, NVS_SIZE: NVS_SIZE };
  root.HLRFlash = api;
  if (typeof module !== 'undefined' && module.exports) module.exports = api;
})(typeof window !== 'undefined' ? window : this);
