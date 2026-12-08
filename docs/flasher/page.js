// The web flasher page (docs/index.html): hardware choice, settings, install button.
// Settings logic and the NVS image: flasher.js. The settings editor: demo/ in provisioning mode.
(function () {
  'use strict';
  var F = window.HLRFlash, HLR = window.HLR;
  var LS_HW = 'hlr-flasher-hw', LS_MODE = 'hlr-flasher-settings';
  var $ = function (s) { return document.querySelector(s); };
  var variants = [], cur = null, mode = 'keep', cfg = null, nvsUrl = null, manUrl = null, lastKey = '';

  function esc(s) { return String(s).replace(/[&<>"]/g, function (c) { return { '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]; }); }
  function lsGet(k) { try { return localStorage.getItem(k); } catch (e) { return null; } }
  function lsSet(k, v) { try { localStorage.setItem(k, v); } catch (e) {} }

  // ---------------------------------------------------------------- hardware
  function loadVariants() {
    return fetch('flasher/variants.json', { cache: 'no-store' }).then(function (r) { return r.json(); }).then(function (j) {
      variants = j.variants;
      return Promise.all(variants.map(function (v) {
        v.url = new URL('flasher/' + v.manifest, location.href).href;
        return fetch(v.url, { cache: 'no-store' }).then(function (r) {
          if (!r.ok) throw new Error('no manifest');
          return r.json();
        }).then(function (m) {
          v.man = m;
          var app = m.builds[0].parts.filter(function (p) { return p.offset === 0x10000; })[0];
          return fetch(new URL(app.path, v.url).href, { method: 'HEAD', cache: 'no-store' }).then(function (r) { v.ok = r.ok; });
        }).catch(function () { v.ok = false; });
      }));
    });
  }

  function renderHw() {
    var saved = lsGet(LS_HW);
    var first = variants.filter(function (v) { return v.ok; })[0];
    cur = variants.filter(function (v) { return v.id === saved && v.ok; })[0] || first || null;
    $('#hw').innerHTML = variants.map(function (v) {
      return '<label class="opt' + (v.ok ? '' : ' off') + '"><input type="radio" name="hw" value="' + esc(v.id) + '"' +
        (cur === v ? ' checked' : '') + (v.ok ? '' : ' disabled') + '><span><b>' + esc(v.name) + '</b>' +
        (v.ok ? ' <span class="mut">v' + esc(v.man.version) + '</span>' : ' <span class="tag">not on the web flasher yet</span>') +
        '<br><span class="mut">' + esc(v.detail) + (v.ok ? '' : ' Use the image from the <a href="https://github.com/oshri-almog/HaLowRouter/releases/latest">latest release</a> with esptool for now.') +
        (v.ok && v.license ? ' Contains Morse Micro software under its <a href="flasher/' + esc(v.license) + '">binary license</a>.' : '') +
        '</span></span></label>';
    }).join('');
    Array.prototype.forEach.call(document.querySelectorAll('input[name=hw]'), function (i) {
      i.onchange = function () {
        if (editorDirty() && !confirm('The settings editor has unsaved changes for the ' + cur.name + '. Discard them and switch?')) {
          i.checked = false;
          var back = document.querySelector('input[name=hw][value="' + cur.id + '"]');
          if (back) back.checked = true;
          return;
        }
        selectHw(i.value);
      };
    });
    if (cur) selectHw(cur.id);
    else failed('The firmware files could not be loaded. Reload the page.');
  }

  function selectHw(id) {
    cur = variants.filter(function (v) { return v.id === id; })[0];
    lsSet(LS_HW, id);
    $('#ver').textContent = cur && cur.man ? 'v' + cur.man.version : '';
    $('#hwName').textContent = cur ? cur.name : '';
    Array.prototype.forEach.call(document.querySelectorAll('[data-hw]'), function (e) {
      e.style.display = e.getAttribute('data-hw').split(' ').indexOf(cur.board) >= 0 ? '' : 'none';
    });
    cfg = null;
    loadEditor();
    update();
  }

  function failed(msg) {   // nothing installable: say so where the install button would be
    cur = null;
    $('#instWhy').textContent = msg;
    $('#instWhy').style.display = '';
    $('#instBtn').style.display = 'none';
  }

  // ---------------------------------------------------------------- settings
  function editorSrc() { return 'demo/index.html?provision=1&board=' + encodeURIComponent(cur.board) + '#wizard'; }
  function editorKey() { return 'hlr-prov-v1-' + cur.board; }

  function loadEditor() {
    var f = $('#editor');
    if (mode !== 'mine' || !cur) return;
    var src = editorSrc(), at = '';
    try { at = f.contentWindow.location.href; } catch (e) {}
    if (f.getAttribute('src') !== src || at.indexOf('board=' + cur.board) < 0) {
      try { f.contentWindow.onbeforeunload = null; } catch (e) {}   // the switch was confirmed already
      f.setAttribute('src', src);
    }
    // the saved draft, before the editor has said anything
    if (!cfg) {
      try {
        var st = JSON.parse(lsGet(editorKey()) || 'null');
        if (st && st.cfg && st.board === cur.board) cfg = HLR.exportConfig(st.cfg);
      } catch (e) {}
    }
  }

  function editorDirty() {
    try {
      var d = $('#editor').contentDocument, b = d && d.getElementById('saveBar');
      return !!(b && !b.classList.contains('hide'));
    } catch (e) { return false; }
  }

  function setMode(m) {
    mode = m;
    lsSet(LS_MODE, m);
    $('#edWrap').style.display = m === 'mine' ? '' : 'none';
    loadEditor();
    update();
  }

  window.addEventListener('message', function (e) {
    if (e.origin !== location.origin || !e.data || e.data.type !== 'hlr-config') return;
    if (!cur || e.data.board !== cur.board) return;
    cfg = e.data.cfg;
    update();
  });

  // ---------------------------------------------------------------- state -> install button
  function setNvs(bytes) {
    if (nvsUrl) URL.revokeObjectURL(nvsUrl);
    nvsUrl = bytes ? URL.createObjectURL(new Blob([bytes], { type: 'application/octet-stream' })) : null;
  }

  function update() {
    var sum = $('#sum'), btn = $('#instBtn'), why = '', label = '', bytes = null, patch = null, pinned = false;
    if (!cur) return;   // nothing loaded (failed() said why)
    if (!cur.ok) why = 'Pick the hardware first.';
    else if (mode === 'mine') {
      if (editorDirty()) why = 'Save your changes in the settings editor first (the Save button at the bottom of the editor).';
      else if (!cfg) why = 'The settings editor is still loading.';
      else {
        var us = F.usbSafe(HLR, cur.board, cur.backend, F.settingsPatch(HLR, cur.board, cur.backend, cfg), cfg);
        patch = us.patch;
        pinned = us.pinned;
        var err = F.checkPatch(HLR, cur.board, cur.backend, patch);
        if (err) why = 'These settings would be refused by the board: ' + err;
        else {
          try { bytes = Object.keys(patch).length ? F.nvsImage(JSON.stringify(patch)) : F.blankNvs(); }
          catch (e) { why = e.message; }
          label = 'with your settings';
        }
      }
      var lines = patch ? F.describe(patch) : [];
      sum.innerHTML = !patch ? '' : lines.length
        ? '<p><b>' + lines.length + ' setting' + (lines.length === 1 ? '' : 's') + ' differ from the factory defaults</b> and will be written:</p>' +
          '<div class="tw"><table><tr><th>Setting</th><th>Value</th></tr>' +
          lines.map(function (l) { return '<tr><td><code>' + esc(l.key) + '</code></td><td>' + esc(l.value) + '</td></tr>'; }).join('') + '</table></div>' +
          (pinned ? '<p class="mut">The USB LAN is written too: with the board&rsquo;s own USB subnet (from its MAC address) some of these addresses could clash with it.</p>' : '')
        : '<p>All settings are the factory defaults: the board starts like a new one.</p>';
      $('#dlBtn').disabled = !patch || !lines.length;
    } else if (mode === 'factory') {
      bytes = F.blankNvs();
      label = 'factory settings';
    }
    // the button's manifest, rebuilt only when something changed
    var key = cur && cur.ok ? cur.id + '|' + mode + '|' + (bytes ? F.crc32(bytes) : '-') + '|' + F.eraseGuarded() : '';
    if (key && key !== lastKey && !why) {
      lastKey = key;
      setNvs(bytes);
      var m = F.buildManifest(cur.man, cur.url, nvsUrl, label);
      if (manUrl) URL.revokeObjectURL(manUrl);
      manUrl = URL.createObjectURL(new Blob([JSON.stringify(m)], { type: 'application/json' }));
      btn.setAttribute('manifest', manUrl);
    }
    if (why) lastKey = '';
    $('#instWhy').textContent = why;
    $('#instWhy').style.display = why ? '' : 'none';
    btn.style.display = why ? 'none' : '';
    $('#instWhat').textContent = !cur ? '' : mode === 'keep' ? 'The firmware only: the settings on the board stay as they are.'
      : mode === 'factory' ? 'The firmware and empty settings: the board starts with its factory settings.'
      : 'The firmware and the settings above.';
  }

  function download() {
    if (!cfg || !cur) return;
    var patch = F.usbSafe(HLR, cur.board, cur.backend, F.settingsPatch(HLR, cur.board, cur.backend, cfg), cfg).patch;
    var a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([JSON.stringify(patch, null, 1)], { type: 'application/json' }));
    a.download = 'halowrouter-' + cur.id + '-settings.json';
    document.body.appendChild(a); a.click(); a.remove();
    setTimeout(function () { URL.revokeObjectURL(a.href); }, 2000);
  }

  function startOver() {
    if (!cur || !confirm('Discard the settings in the editor and start again from the factory defaults?')) return;
    try { localStorage.removeItem(editorKey()); } catch (e) {}
    cfg = null;
    var f = $('#editor');
    try { f.contentWindow.onbeforeunload = null; } catch (e) {}
    f.setAttribute('src', 'about:blank');
    setTimeout(function () { f.setAttribute('src', editorSrc()); }, 50);
    update();
  }

  // ---------------------------------------------------------------- RC32 license (flasher.js hookLicense)
  function licenseReport(r) {
    var n = $('#licNote'), id = r.chipId ? r.chipId.toUpperCase() : '';
    var how = 'HaLow, 2.4 GHz Wi-Fi and the USB network will not start until it has one. Look up chip ID <code>' + esc(id) +
      '</code> on <a href="https://resource.heltec.cn/search">Heltec&rsquo;s license site</a> (or ask support@heltec.cn), then type ' +
      '<code>AT+CDKEY=</code> and the license&rsquo;s 32 hex digits (no <code>0x</code> or commas) on the board&rsquo;s serial console (115200 baud).';
    var msg = r.state === 'added' ? 'This RC32 had no HaLow license (it had been erased). Its license (chip ID <code>' + esc(id) +
        '</code>) was fetched from Heltec and written with the firmware.'
      : r.state === 'not_found' ? '<b>This RC32 has no HaLow license</b>, and Heltec&rsquo;s site has none for chip ID <code>' + esc(id) + '</code>. ' + how
      : r.state === 'failed' ? '<b>This RC32 may have no HaLow license</b>: it could not be checked or fetched (' + esc(r.error) + '). ' + (id ? how : '')
      : '';
    if (window.console) console.log('HaLow license:', r.state, id, r.error || '');
    n.innerHTML = msg;
    n.style.display = msg ? '' : 'none';
  }

  // ---------------------------------------------------------------- start
  document.addEventListener('DOMContentLoaded', function () {
    if (!F || !HLR) { failed('The flasher scripts did not load. Reload the page.'); return; }
    var m = lsGet(LS_MODE);
    if (m !== 'factory' && m !== 'mine') m = 'keep';
    Array.prototype.forEach.call(document.querySelectorAll('input[name=set]'), function (i) {
      i.checked = i.value === m;
      i.onchange = function () { if (i.checked) setMode(i.value); };
    });
    $('#dlBtn').onclick = download;
    $('#resetBtn').onclick = startOver;
    $('#edWrap').style.display = m === 'mine' ? '' : 'none';
    mode = m;
    loadVariants().then(renderHw).catch(function () { failed('The firmware list could not be loaded. Reload the page.'); });
    // ESP Web Tools would erase the whole chip (and an RC32's HaLow license): see flasher.js
    F.guardErase().then(update, update);
    // an RC32 without its HaLow license gets it back from Heltec on install
    F.hookLicense(window, { enabled: function () { $('#licNote').style.display = 'none'; return !!cur && cur.backend === 'heltec'; }, report: licenseReport });
    // unsaved edits in the editor hold the install button back
    setInterval(function () { if (mode === 'mine') update(); }, 700);
  });
})();
