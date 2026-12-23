// eMule Qt web interface: the parts that run in the browser. Loaded by eMule.tmpl's footer,
// after its header script (esc, toast, showMenu, act, liveRefresh ... come from there).
// Everything goes through POST ui/api {op, args}: the REST operations, on the login cookie.
// Texts: T() with the English one; scripts/extract_web_strings.py collects them.
'use strict';
var UI = (function () {

function T(s) { return (window.EMQ_T && window.EMQ_T[s]) || s; }
function $(sel, root) { return (root || document).querySelector(sel); }
function $$(sel, root) { return [].slice.call((root || document).querySelectorAll(sel)); }
function on(root, type, sel, fn) {
  root.addEventListener(type, function (e) {
    var t = e.target.closest && e.target.closest(sel);
    if (t && root.contains(t)) fn.call(t, e, t);
  });
}

// --- core calls ------------------------------------------------------------------------------

function api(op, args) {
  return fetch('ui/api', {
    method: 'POST', credentials: 'same-origin', cache: 'no-store',
    headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ op: op, args: args || {} })
  }).catch(function () { throw new Error(T('Could not reach the eMule core.')); }).then(function (r) {
    return r.json().catch(function () { return {}; }).then(function (j) {
      if (r.status === 401) location.reload();
      if (!r.ok) throw new Error(j.error && j.error.message || T('Could not reach the eMule core.'));
      return j;
    });
  });
}
// A user's action: says what came of it, then refreshes the page.
function run(op, args, done) {
  return api(op, args).then(function (j) {
    if (done) toast(typeof done === 'function' ? done(j) : done);
    liveRefresh();
    return j;
  }, function (e) { toast(e.message, true); return null; });
}
// A read that fails quietly: the view keeps what it has.
function read(op, args) { return api(op, args).catch(function () { return null; }); }

// --- formats ---------------------------------------------------------------------------------

function size(n) { return archiveSize(+n || 0); }
function rate(n) { return +n > 0 ? size(Math.round(n)) + '/s' : ''; }
function num(n) { return (+n || 0).toLocaleString(); }
function date(sec) { return +sec > 0 ? new Date(sec * 1000).toLocaleString() : '—'; }
function dur(sec) {
  sec = Math.max(0, Math.round(+sec || 0));
  var d = Math.floor(sec / 86400), h = Math.floor(sec % 86400 / 3600), m = Math.floor(sec % 3600 / 60), p = function (x) { return (x < 10 ? '0' : '') + x; };
  return (d ? d + 'd ' : '') + h + ':' + p(m) + ':' + p(sec % 60);
}
function pct(a, b) { return b > 0 ? (a * 100 / b).toFixed(1) + '%' : '0%'; }
function yes(b) { return b ? T('Yes') : T('No'); }
function stars(r) {
  return [T('Not rated'), T('Fake'), T('Poor'), T('Fair'), T('Good'), T('Excellent')][+r] || '';
}
function country(cc) {
  if (!/^[A-Za-z]{2}$/.test(cc || '')) return '';
  var name = cc;
  try { name = new Intl.DisplayNames([document.documentElement.lang || 'en'], { type: 'region' }).of(cc.toUpperCase()); } catch (e) { }
  var flag = cc.toUpperCase().replace(/./g, function (c) { return String.fromCodePoint(127397 + c.charCodeAt(0)); });
  return '<span title="' + esc(name) + '">' + flag + ' ' + esc(cc.toUpperCase()) + '</span>';
}

// --- dialogs, tabs, tables -------------------------------------------------------------------

// A dialog that goes when closed. d.body takes the content; d.alive() while open.
function dialog(title, wide) {
  var d = document.createElement('dialog');
  d.className = 'rg-dialog ui-dialog' + (wide ? ' ui-wide' : '');
  d.setAttribute('aria-label', title);
  d.innerHTML = '<div class="section-header ui-dtitle"></div><div class="ui-dbody"></div><div class="rg-buttons"><button type="button" class="ui-close">' + esc(T('Close')) + '</button></div>';
  $('.ui-dtitle', d).textContent = title;
  document.body.appendChild(d);
  $('.ui-close', d).onclick = function () { d.close(); };
  d.addEventListener('close', function () { d.remove(); });
  if (d.showModal) d.showModal(); else d.setAttribute('open', '');
  return { el: d, body: $('.ui-dbody', d), close: function () { d.close(); }, alive: function () { return d.isConnected; } };
}
// Tabs in @p host; each {id, label, draw(pane)} draws when it opens. Remembers the last one.
function tabs(host, key, list, first) {
  host.innerHTML = '<div class="ui-tabs" role="tablist"></div><div class="ui-pane" role="tabpanel"></div>';
  var bar = $('.ui-tabs', host), pane = $('.ui-pane', host);
  function open(id) {
    var t = list.find(function (x) { return x.id === id; }) || list[0];
    if (!t) return;
    sset('tab:' + key, t.id, true);
    $$('button', bar).forEach(function (b) { b.setAttribute('aria-selected', String(b.dataset.id === t.id)); });
    var p = pane.cloneNode(false); pane.replaceWith(p); pane = p;   // drops the old tab's handlers
    pane.dataset.tab = t.id;
    t.draw(pane);
  }
  list.forEach(function (t) {
    var b = document.createElement('button');
    b.type = 'button'; b.className = 'un-cattab'; b.dataset.id = t.id; b.textContent = t.label; b.setAttribute('role', 'tab');
    b.onclick = function () { open(t.id); };
    bar.appendChild(b);
  });
  open(first || sget('tab:' + key, true));
  return { open: open, pane: function () { return pane; } };
}
function facts(rows) {
  return '<div class="un-details-grid">' + rows.map(function (r) { return '<span class="k">' + esc(r[0]) + '</span><span>' + (r[2] ? r[1] : esc(r[1])) + '</span>'; }).join('') + '</div>';
}
function note(text) { return '<p class="ui-note">' + esc(text) + '</p>'; }

// A list from JSON, sortable like the page's own. cols: {label, cls, v(row) sort value, h(row) markup or t(row) text}.
function grid(host, key, cols, rows, opts) {
  opts = opts || {};
  var t = $('table', host);
  if (!t) {
    host.innerHTML = '<div class="filterbar" data-for="' + esc(key) + '"><input type="search" class="flt-text" placeholder="' + esc(T('Filter')) + '" aria-label="' + esc(T('Filter')) + '"> <select class="flt-status" hidden></select> <span class="flt-count"></span></div>'
      + '<div class="table-scroll"><table class="data-table" data-filter="' + esc(key) + '"><thead><tr></tr></thead><tbody></tbody></table></div>';
    t = $('table', host);
    t.tHead.rows[0].innerHTML = cols.map(function (c) { return '<th class="' + (c.cls || '') + '">' + esc(c.label) + '</th>'; }).join('');
    $('.flt-text', host).addEventListener('input', function () { arrange(t); });
  }
  if (opts.status) bindStatus(t, $('.filterbar', host));
  t.tBodies[0].innerHTML = rows.map(function (r, i) {
    var st = opts.status ? opts.status(r) : null;
    return '<tr data-i="' + i + '"' + (opts.id ? ' data-id="' + esc(opts.id(r)) + '"' : '') + (opts.cls ? ' class="' + esc(opts.cls(r)) + '"' : '')
      + (st ? ' data-status="' + esc(st[0]) + '" data-status-text="' + esc(st[1]) + '"' : '') + (opts.menu ? ' data-menu' : '') + '>'
      + cols.map(function (c) {
        var v = c.v ? c.v(r) : null;
        return '<td class="' + (c.cls || '') + '"' + (v != null ? ' data-v="' + esc(v) + '"' : '') + '>' + (c.h ? c.h(r) : esc(c.t ? c.t(r) : v)) + '</td>';
      }).join('') + '</tr>';
  }).join('') || '<tr class="flt-skip"><td colspan="' + cols.length + '" class="center">' + esc(opts.empty || T('Nothing to show.')) + '</td></tr>';
  t._rows = rows;
  if (opts.menu && !t._menu) {
    t.addEventListener('contextmenu', function (e) {
      var tr = e.target.closest('tbody tr'); if (!tr || !tr.dataset.i) return;
      menu(e, opts.menu(t._rows[+tr.dataset.i]));
    });
    t._menu = true;
  }
  arrange(t);
}
function bindStatus(t, bar) {
  var sel = $('.flt-status', bar);
  if (sel._bound) return;
  sel._bound = true;
  sel.addEventListener('change', function () { bar.dataset.status = sel.value; arrange(t); });
}

// A context menu: [{icon, label, run, ask}], null = separator.
function menu(e, items) {
  var m = $('#uimenu');
  if (!m) { m = document.createElement('div'); m.id = 'uimenu'; m.className = 'popmenu'; document.body.appendChild(m); }
  m.innerHTML = '';
  fill(m, items);
  // above a modal dialog only inside it
  var host = (e.target.closest && e.target.closest('dialog')) || document.body;
  if (m.parentNode !== host) host.appendChild(m);
  m.style.position = host === document.body ? '' : 'fixed';
  showMenu(host === document.body ? e : { pageX: e.clientX, pageY: e.clientY, preventDefault: function () { e.preventDefault(); } }, m);
  focusMenu(m);
}
function fill(m, items) {
  items.forEach(function (it) {
    if (it === undefined || it === false) return;
    if (!it) { m.insertAdjacentHTML('beforeend', SEP); return; }
    var a = document.createElement('a');
    a.href = '#'; a.className = 'menuitems' + (it.cur ? ' sm-cur' : ''); a.innerHTML = ic(it.icon || 'l_none') + esc(it.label);
    a.onclick = function () { hideMenu(); if (!it.ask || confirm(it.ask)) it.run(); return false; };
    m.appendChild(a);
  });
}
function focusMenu(m) { if (menu.byKey) { var a = $('a', m); if (a) a.focus(); } menu.byKey = false; }
document.addEventListener('keydown', function (e) {
  if (!activeMenu) return;
  if (e.key === 'Escape') { hideMenu(); e.preventDefault(); if (lastRow.btn) refocus(); return; }
  if (e.key !== 'ArrowDown' && e.key !== 'ArrowUp') return;
  var a = $$('a', activeMenu), i = a.indexOf(document.activeElement);
  if (a.length) { a[(i + (e.key === 'ArrowDown' ? 1 : a.length - 1) + a.length) % a.length].focus(); e.preventDefault(); }
});

// A question with one or more fields: [{name, label, value, type, max, min, opts}].
function ask(title, fields, label, go) {
  var d = dialog(title);
  d.body.innerHTML = '<form class="ui-form">' + fields.map(function (f) {
    var id = 'ask-' + f.name, v = f.value == null ? '' : f.value;
    var c = f.opts ? '<select id="' + id + '" name="' + f.name + '">' + f.opts.map(function (o) { return '<option value="' + esc(o[0]) + '"' + (String(o[0]) === String(v) ? ' selected' : '') + '>' + esc(o[1]) + '</option>'; }).join('') + '</select>'
      : f.type === 'textarea' ? '<textarea id="' + id + '" name="' + f.name + '" rows="8" spellcheck="false">' + esc(v) + '</textarea>'
        : '<input id="' + id + '" name="' + f.name + '" type="' + (f.type || 'text') + '" value="' + esc(v) + '"' + (f.max ? (f.type === 'number' ? ' max="' : ' maxlength="') + f.max + '"' : '') + (f.min != null ? ' min="' + f.min + '"' : '') + (f.req ? ' required' : '') + ' autocomplete="off">';
    return '<label for="' + id + '">' + esc(f.label) + '</label>' + c;
  }).join('') + '<span></span><button type="submit">' + esc(label) + '</button></form>';
  $('form', d.body).onsubmit = function (e) {
    e.preventDefault();
    var o = {};
    fields.forEach(function (f) { o[f.name] = e.target.elements[f.name].value; });
    var r = go(o);
    if (r && r.then) r.then(function (j) { if (j) d.close(); }); else if (r !== false) d.close();
  };
  return d;
}

// --- lists: sorting, pages, columns, row buttons ----------------------------------------------
// Works on every table[data-filter]. The live refresh swaps the rows; emq:live puts all of it back.

var PAGE_ROWS = 200;
var lastRow = { key: '', id: '', btn: false };
var UNIT = { b: 1, byte: 1, bytes: 1, kb: 1024, kib: 1024, mb: 1048576, mib: 1048576, gb: 1073741824, gib: 1073741824, tb: 1099511627776, tib: 1099511627776 };

function cellValue(td) {
  if (!td) return '';
  var s = td.dataset.v != null ? td.dataset.v : td.textContent.trim();
  if (s !== '' && !isNaN(s)) return +s;
  if (td.dataset.v != null) return s.toLowerCase();
  // "1.5 GB", "12 KB/s", "35%"
  var m = /^([\d][\d.,]*)\s*(%|[a-z]+)?(?:\/s)?(?:\s|$|\()/i.exec(s);
  if (m && (!m[2] || m[2] === '%' || UNIT[m[2].toLowerCase()])) {
    var n = parseFloat(m[1].replace(/,(?=\d{3}\b)/g, '').replace(',', '.'));
    if (!isNaN(n)) return n * (m[2] && UNIT[m[2].toLowerCase()] || 1);
  }
  return s.toLowerCase();
}
var collator = new Intl.Collator(undefined, { numeric: true, sensitivity: 'base' });
function compare(a, b) {
  if (typeof a === 'number' && typeof b === 'number') return a - b;
  if (a === '' || b === '') return a === b ? 0 : a === '' ? 1 : -1;
  return typeof a === 'number' ? -1 : typeof b === 'number' ? 1 : collator.compare(a, b);
}
function sortState(key) { try { return JSON.parse(sget('sort:' + key) || 'null'); } catch (e) { return null; } }
function sortRows(t, key) {
  var st = sortState(key), body = t.tBodies[0];
  $$('th', t.tHead).forEach(function (th, i) { th.setAttribute('aria-sort', st && st.c === i ? (st.d ? 'descending' : 'ascending') : 'none'); });
  if (!st || !body) return;
  // a row without its own place (file lists under a row) follows the one before it
  var groups = [];
  [].forEach.call(body.rows, function (r) {
    if ((r.classList.contains('flt-skip') || r.dataset.in) && groups.length) groups[groups.length - 1].rows.push(r);
    else groups.push({ v: cellValue(r.cells[st.c]), rows: [r], i: groups.length });
  });
  function order(a, b) { return (st.d ? compare(b.v, a.v) : compare(a.v, b.v)) || a.i - b.i; }
  groups.sort(order);
  var want = [];
  groups.forEach(function (g) {
    // a package's items sort as the packages do; a torrent's files keep their order
    if (g.rows[0].classList.contains('tree-head'))
      g.rows = g.rows.slice(0, 1).concat(g.rows.slice(1).map(function (r, i) { return { v: cellValue(r.cells[st.c]), r: r, i: i }; }).sort(order).map(function (x) { return x.r; }));
    want = want.concat(g.rows);
  });
  if (!want.some(function (r, i) { return r !== body.rows[i]; })) return;
  var f = document.createDocumentFragment();
  want.forEach(function (r) { f.appendChild(r); });
  body.appendChild(f);
}

function columnState(key) { try { return JSON.parse(sget('cols:' + key) || '{}') || {}; } catch (e) { return {}; } }
function columnStyle(key) {
  var st = columnState(key), el = document.getElementById('cols-' + key);
  if (!el) { el = document.createElement('style'); el.id = 'cols-' + key; document.head.appendChild(el); }
  var at = 'table[data-filter="' + key + '"] tr:is(:not(.flt-skip),.tree-child)>:nth-child(', css = '';
  (st.hide || []).forEach(function (i) { css += at + (i + 1) + '){display:none !important}'; });
  Object.keys(st.width || {}).forEach(function (i) { css += at + (+i + 1) + '){width:' + st.width[i] + 'px;max-width:' + st.width[i] + 'px;min-width:' + Math.min(st.width[i], 40) + 'px;overflow:hidden;text-overflow:ellipsis}'; });
  el.textContent = css;
}
function columnMenu(e, t, key) {
  var st = columnState(key), hide = st.hide || [];
  var items = $$('th', t.tHead).map(function (th, i) {
    var label = (th.dataset.label || '').trim();
    if (!label || th.classList.contains('chk')) return undefined;
    var off = hide.indexOf(i) >= 0;
    return { icon: off ? 'l_none' : 'l_showcat', label: label, cur: !off, run: function () {
      st.hide = off ? hide.filter(function (x) { return x !== i; }) : hide.concat(i);
      // one has to stay
      if (st.hide.length >= $$('th:not(.chk)', t.tHead).length) return;
      sset('cols:' + key, JSON.stringify(st)); columnStyle(key);
    } };
  });
  items.push(null, { icon: 'l_clear', label: T('Reset columns'), run: function () { sset('cols:' + key, '{}'); sset('sort:' + key, 'null'); columnStyle(key); liveRefresh(); arrange(t); } });
  menu(e, items);
}

function rowId(tr) {
  var c = $('input[type=checkbox]', tr);
  return tr.dataset.hash || tr.dataset.id || (tr.dataset.ip ? tr.dataset.ip + ':' + tr.dataset.port : c && c.value || '');
}
function headers(t, key) {
  if (t.tHead._ui) return;
  t.tHead._ui = true;
  $$('th', t.tHead).forEach(function (th, i) {
    th.dataset.label = th.textContent.trim();
    if (!th.dataset.label) return;
    th.tabIndex = 0; th.classList.add('ui-sort');
    var grip = document.createElement('span');
    grip.className = 'ui-grip'; grip.title = T('Drag to change the width, double-click to reset');
    th.appendChild(grip);
    function sort() {
      var st = sortState(key);
      // up, down, then the core's own order
      st = !st || st.c !== i ? { c: i, d: 0 } : st.d ? null : { c: i, d: 1 };
      sset('sort:' + key, JSON.stringify(st));
      if (st) arrange(t); else { if (t._rows) arrange(t); LIVE.html = {}; liveRefresh(); $$('th', t.tHead).forEach(function (x) { x.setAttribute('aria-sort', 'none'); }); }
    }
    th.addEventListener('click', function (e) { if (e.target !== grip && !th._drag) sort(); th._drag = false; });
    th.addEventListener('keydown', function (e) { if (e.key === 'Enter' || e.key === ' ') { sort(); e.preventDefault(); } });
    function width(px) {
      var st = columnState(key); st.width = st.width || {};
      if (px) st.width[i] = px; else delete st.width[i];
      sset('cols:' + key, JSON.stringify(st)); columnStyle(key);
    }
    grip.addEventListener('dblclick', function () { width(0); });
    grip.addEventListener('pointerdown', function (e) {
      var x = e.clientX, w = th.offsetWidth, now = 0;
      e.preventDefault(); grip.setPointerCapture(e.pointerId);
      grip.onpointermove = function (m) { now = Math.max(30, Math.round(w + m.clientX - x)); th._drag = true; width(now); };
      grip.onpointerup = grip.onpointercancel = function () { grip.onpointermove = null; };
    });
  });
}
// Sort, filter, page, row buttons: after every change of the rows.
function arrange(t) {
  var key = t.getAttribute('data-filter');
  if (!t.tHead || !t.tBodies.length) return;
  headers(t, key);
  columnStyle(key);
  sortRows(t, key);
  filterApply(key);   // ends in rows()
}
var pageAt = {};

// Rows that open: tr[data-group] holds the tr[data-in] after it, hoster packages their items,
// torrents their files. A torrent's files are asked for (?open=) only while it is open.
var MAX_OPEN = 100;   // the core's kMaxOpen
var fileRows = {};    // the last file rows of each open torrent
function treeOpen(key, list) {
  if (list) sset('tree:' + key, JSON.stringify(list.slice(-MAX_OPEN)), true);
  try { return JSON.parse(sget('tree:' + key, true) || '[]') || []; } catch (e) { return []; }
}
// Open folders in a torrent: "<torrent>\n<path>", kept beside the open torrents.
function dirsOpen(key, list) {
  if (list) sset('treedirs:' + key, JSON.stringify(list.slice(-1000)), true);
  try { return JSON.parse(sget('treedirs:' + key, true) || '[]') || []; } catch (e) { return []; }
}
function openRows() {
  var t = $('table[data-filter="torrents"]'); if (!t) return [];
  var open = treeOpen('torrents');
  return $$('tr[data-group]', t).map(function (r) { return r.dataset.group; }).filter(function (g) { return g && open.indexOf(g) >= 0; });
}
function treeShow(t, key, all, kids) {
  var open = treeOpen(key), dirs = {}, shut = {}, heads = {};
  dirsOpen(key).forEach(function (d) { dirs[d] = true; });
  all.forEach(function (r) {
    var g = r.dataset.group; if (!g) return;
    heads[g] = r;
    $('.tree-toggle', r).setAttribute('aria-expanded', open.indexOf(g) >= 0);
  });
  kids.forEach(function (r) {
    var h = heads[r.dataset.in];
    r._kept = !r._out && !!h && !h.hidden;
    // a folder's row comes before what is in it, so its own state is known here
    var g = r.dataset.in + '\n', off = !!r.dataset.under && shut[g + r.dataset.under];
    if (r.dataset.dir) {
      shut[g + r.dataset.dir] = off || !dirs[g + r.dataset.dir];
      $('.tree-toggle', r).setAttribute('aria-expanded', !!dirs[g + r.dataset.dir]);
    }
    r.hidden = !r._kept || off || open.indexOf(r.dataset.in) < 0;
  });
  treeChecks(t);
}
// A package's box shows what its items are: all ticked, some, none.
function treeChecks(t) {
  var sum = {};
  $$('tr[data-in] input[type=checkbox]', t).forEach(function (c) {
    var g = c.closest('tr').dataset.in, s = sum[g] = sum[g] || { n: 0, on: 0 };
    s.n++; if (c.checked) s.on++;
  });
  $$('.tree-check', t).forEach(function (c) {
    var s = sum[c.closest('tr').dataset.group] || { n: 0, on: 0 };
    c.checked = s.n > 0 && s.on === s.n; c.indeterminate = s.on > 0 && s.on < s.n;
  });
}
function treeToggle(tr) {
  var t = tr.closest('table'), key = t.getAttribute('data-filter'), g = tr.dataset.group;
  if (tr.dataset.dir) {
    var d = tr.dataset.in + '\n' + tr.dataset.dir, dirs = dirsOpen(key);
    dirsOpen(key, dirs.indexOf(d) >= 0 ? dirs.filter(function (x) { return x !== d; }) : dirs.concat(d));
    filterApply(key);
    return;
  }
  var open = treeOpen(key), was = open.indexOf(g) >= 0;
  treeOpen(key, was ? open.filter(function (x) { return x !== g; }) : open.concat(g));
  filterApply(key);
  if (!was) treeFetch();
}
function treeFetch() {
  var t = $('table[data-filter="torrents"]'); if (!t) return;
  if (!openRows().some(function (g) { return !$$('tr[data-in]', t).some(function (r) { return r.dataset.in === g; }); })) return;
  if (LIVE.busy) setTimeout(treeFetch, 150); else liveRefresh();
}
// An action's answer comes without the files: the last ones stay until the next refresh.
function treeKeep(t) {
  var open = openRows(), have = {};
  $$('tr[data-in]', t).forEach(function (r) { (have[r.dataset.in] = have[r.dataset.in] || []).push(r); });
  Object.keys(fileRows).forEach(function (g) { if (open.indexOf(g) < 0) delete fileRows[g]; });
  open.forEach(function (g) {
    if (have[g]) { fileRows[g] = have[g]; return; }
    var head = $$('tr[data-group]', t).find(function (r) { return r.dataset.group === g; });
    (fileRows[g] || []).slice().reverse().forEach(function (r) { head.after(r); });
  });
}
document.addEventListener('click', function (e) {
  var b = e.target.closest && e.target.closest('.tree-toggle'); if (b) treeToggle(b.closest('tr'));
});
document.addEventListener('dblclick', function (e) {
  var r = e.target.closest && !e.target.closest('a,input,button') && e.target.closest('table[data-filter] tr:is([data-group],[data-dir])');
  if (r && (r.dataset.group || r.dataset.dir)) treeToggle(r);
});
document.addEventListener('change', function (e) {
  var c = e.target, t = c.closest && c.closest('table[data-filter]'); if (!t) return;
  if (c.classList.contains('tree-check')) {
    var g = c.closest('tr').dataset.group, of = $$('tr[data-in]', t).filter(function (r) { return r.dataset.in === g && r._kept; })
      .map(function (r) { return $('input[type=checkbox]', r); });
    var on = !of.every(function (x) { return x.checked; });
    of.forEach(function (x) { x.checked = on; });
  }
  treeChecks(t);
});
document.addEventListener('emq:ticked', function () { $$('table[data-filter]').forEach(treeChecks); });
function rows(t, key, bar) {
  // the category menu beside the status menu
  var all = [].slice.call(t.tBodies[0].rows), cat = $('.flt-cat', bar), cats = {}, order = [];
  all.forEach(function (r) { if (r.dataset.cat && !(r.dataset.cat in cats)) { cats[r.dataset.cat] = r.dataset.catText || r.dataset.cat; order.push(r.dataset.cat); } });
  if (order.length > 1 && !cat) {
    cat = document.createElement('select'); cat.className = 'flt-cat'; cat.setAttribute('aria-label', T('Category'));
    bar.insertBefore(cat, $('.flt-count', bar));
    cat.dataset.want = sget('fltc:' + key, true) || '';
    cat.addEventListener('change', function () { cat.dataset.want = cat.value; sset('fltc:' + key, cat.value, true); filterApply(key); });
  }
  if (cat) {
    var want = order.sort(function (a, b) { return a - b; }).map(function (c) { return c + ':' + cats[c]; }).join('|');
    if (cat.dataset.have !== want) {
      cat.innerHTML = '<option value="">' + esc(T('All categories')) + '</option>' + order.map(function (c) { return '<option value="' + esc(c) + '">' + esc(cats[c]) + '</option>'; }).join('');
      cat.dataset.have = want;
    }
    cat.hidden = order.length < 2;
    cat.value = cat.dataset.want in cats ? cat.dataset.want : '';
    if (cat.value && !cat.hidden) all.forEach(function (r) { if (r.dataset.cat && r.dataset.cat !== cat.value) r.hidden = true; });
  }
  // rows under a row: filtered by now, shown with it and not counted as rows of the page
  var kids = all.filter(function (r) { return r.dataset.in; });
  kids.forEach(function (r) { r._out = r.hidden && !r.classList.contains('flt-skip'); r.hidden = true; });
  // long lists in pages: only what is on screen costs layout
  var shown = all.filter(function (r) { return !r.hidden; }), pages = Math.max(1, Math.ceil(shown.length / PAGE_ROWS));
  var at = pageAt[key] = Math.min(pageAt[key] || 0, pages - 1);
  if (pages > 1) shown.forEach(function (r, i) { if (i < at * PAGE_ROWS || i >= (at + 1) * PAGE_ROWS) r.hidden = true; });
  treeShow(t, key, all, kids);
  var p = $('.ui-pager', bar);
  if (!p) {
    p = document.createElement('span'); p.className = 'ui-pager';
    p.innerHTML = '<button type="button" data-go="-1" aria-label="' + esc(T('Previous page')) + '">‹</button> <span></span> <button type="button" data-go="1" aria-label="' + esc(T('Next page')) + '">›</button>';
    bar.appendChild(p);
    on(p, 'click', 'button', function () { pageAt[key] = Math.max(0, (pageAt[key] || 0) + (+this.dataset.go)); var x = $('table[data-filter="' + key + '"]'); if (x) filterApply(key); });
    var c = document.createElement('button');
    c.type = 'button'; c.className = 'ui-cols'; c.textContent = T('Columns');
    c.onclick = function (e) { e.stopPropagation(); columnMenu(e, $('table[data-filter="' + key + '"]'), key); };
    bar.appendChild(c);
  }
  p.hidden = pages < 2;
  $('span', p).textContent = emqFmt(T('Page %1 of %2'), at + 1, pages);
  // the row menus without a right click
  all.forEach(function (r) {
    if (r.hidden || !(r.hasAttribute('oncontextmenu') || r.hasAttribute('data-menu')) || $('.ui-more', r)) return;
    var td = $('td.left', r) || r.cells[0];
    td.insertAdjacentHTML('afterbegin', '<button type="button" class="ui-more" aria-haspopup="menu" aria-label="' + esc(T('Menu')) + '">⋮</button>');
  });
}
document.addEventListener('click', function (e) {
  var b = e.target.closest && e.target.closest('.ui-more'); if (!b) return;
  e.preventDefault(); e.stopPropagation();
  var tr = b.closest('tr'), r = b.getBoundingClientRect(), t = tr.closest('table');
  lastRow = { key: t.getAttribute('data-filter'), id: rowId(tr), btn: true };
  menu.byKey = e.detail === 0;   // pressed with the keyboard
  tr.dispatchEvent(new MouseEvent('contextmenu', { bubbles: true, cancelable: true, clientX: r.left, clientY: r.bottom, view: window }));
  if (activeMenu) focusMenu(activeMenu);
}, true);
function refocus() {
  var t = lastRow.id && $('table[data-filter="' + lastRow.key + '"]');
  var tr = t && $$('tbody tr', t).find(function (r) { return rowId(r) === lastRow.id; });
  var b = tr && $('.ui-more', tr);
  if (b) b.focus({ preventScroll: true });
}
document.addEventListener('focusin', function (e) {
  var b = e.target.closest && e.target.closest('.ui-more');
  if (b) lastRow = { key: b.closest('table').getAttribute('data-filter'), id: rowId(b.closest('tr')), btn: true };
  else if (!activeMenu) lastRow.btn = false;
});
document.addEventListener('emq:live', function () {
  $$('table[data-filter]').forEach(function (t) { if (t.getAttribute('data-filter') === 'torrents') treeKeep(t); if (!t._rows) arrange(t); });
  // the swap took the focused button with it
  if (lastRow.btn && document.activeElement === document.body) refocus();
});

// --- pushed changes: the list is fetched when the core says so, not only every 3 s -------------

var PUSH = { transfer: 'downloads,uploads,categories', search: 'search', server: 'connection', sinfo: 'connection', kad: 'kad', messages: 'friends', shared: 'shared', usenet: 'usenet', clients: 'uploads' };
var PUSH_TYPES = ['downloads.changed', 'connection.changed', 'search.results', 'search.state', 'uploads.changed', 'kad.changed', 'friends.changed', 'categories.changed', 'usenet.changed', 'usenet.finished'];
var source = null, pushTimer = 0;
function push() {
  var topics = PUSH[curPage()];
  // a hidden tab holds no connection: browsers allow six per site
  if (!ADMIN || !topics || !window.EventSource || document.hidden) { if (source) { source.close(); source = null; } return; }
  if (source) return;
  source = new EventSource('ui/events?topics=' + topics);
  var changed = function () {
    if (pushTimer) return;
    pushTimer = setTimeout(function () { pushTimer = 0; if (!liveBlocked()) liveRefresh(); document.dispatchEvent(new Event('emq:push')); }, 700);
  };
  PUSH_TYPES.forEach(function (n) { source.addEventListener(n, changed); });
  source.onerror = function () { if (source && source.readyState === 2) source = null; };   // refused: polling goes on
}
document.addEventListener('visibilitychange', push);

// Repeats fn every ms while the element is on the page, the tab is visible and the last run is done.
function every(el, ms, fn) {
  var busy = false;
  function tick() {
    if (!el.isConnected) return;
    if (!busy && !document.hidden && !activeMenu) {
      busy = true;
      Promise.resolve(fn()).catch(function () { }).then(function () { busy = false; });
    }
    setTimeout(tick, ms);
  }
  tick();
}

// --- peers -----------------------------------------------------------------------------------

var ORIGIN = { server: T('Server'), kad: 'Kad', sourceExchange: T('Source exchange'), passive: T('Passive'), link: T('Link'), saved: T('Saved sources'), other: T('Other') };
var IDENT = { identified: T('Identified'), failed: T('Failed'), badGuy: T('Wrong identity'), needed: T('Pending'), notAvailable: T('Not available') };

// No column shows a peer's IP address: only Torrents and the server list do.
function clientCols(list) {
  var c = {
    country: { label: T('Country'), cls: 'center', v: function (r) { return r.country || ''; }, h: function (r) { return country(r.country); } },
    name: { label: T('User Name'), cls: 'left', v: function (r) { return r.userName; } },
    soft: { label: T('Client'), cls: 'left opt', v: function (r) { return r.software; } },
    file: { label: T('File Name'), cls: 'left', v: function (r) { return r.uploadFileName || r.reqFileName || ''; } },
    down: { label: T('Download'), cls: 'opt', v: function (r) { return r.downDatarate; }, t: function (r) { return rate(r.downDatarate) || r.downloadState; } },
    up: { label: T('Upload'), cls: 'opt', v: function (r) { return r.upDatarate; }, t: function (r) { return rate(r.upDatarate) || r.uploadState; } },
    tdown: { label: T('Downloaded'), cls: 'right opt', v: function (r) { return r.transferredDown; }, t: function (r) { return size(r.transferredDown); } },
    tup: { label: T('Uploaded'), cls: 'right opt', v: function (r) { return r.transferredUp; }, t: function (r) { return size(r.transferredUp); } },
    rank: { label: T('Queue Rank'), cls: 'opt', v: function (r) { return r.remoteQueueRank || ''; } },
    score: { label: T('Score'), cls: 'opt', v: function (r) { return r.queueScore; } },
    rating: { label: T('Rating'), cls: 'opt', v: function (r) { return r.queueRating; } },
    wait: { label: T('Waiting Time'), cls: 'opt', v: function (r) { return r.waitTimeMs; }, t: function (r) { return dur(r.waitTimeMs / 1000); } },
    ratio: { label: T('Credit Ratio'), cls: 'opt', v: function (r) { return r.creditRatio; }, t: function (r) { return (+r.creditRatio || 1).toFixed(2); } },
    origin: { label: T('Origin'), cls: 'opt', v: function (r) { return ORIGIN[r.origin] || ''; } },
    ident: { label: T('Identity'), cls: 'opt', v: function (r) { return IDENT[r.identity] || ''; } }
  };
  return list.map(function (k) { return c[k]; });
}
function clientMenu(r, extra) {
  var h = r.userHash, known = h && !/^0+$/.test(h);
  return (extra || []).concat([
    known && { icon: 'l_info', label: T('Details'), run: function () { clientDetails(h); } },
    known && { icon: 'h_messages', label: T('Send Message'), run: function () { location.href = '?w=messages&peer=' + h.toUpperCase(); } },
    known && r.sharesViewable !== false && { icon: 'l_shared', label: T('View Shared Files'), run: function () { browse(h); } },
    known && !r.isFriend && { icon: 'l_friend', label: T('Add Friend'), run: function () { ajaxPost({ w: 'messages', op: 'addfriend', hash: h, addr: r.addr, port: r.port, name: r.userName, ret: curRet() }); } },
    known && r.isBanned && { icon: 'l_resume', label: T('Unban'), run: function () { run('clients.unban', { hash: h }, T('The ban was lifted.')); } }
  ]);
}
function browse(hash) {
  run('clients.browse', { hash: hash }, T('Asked for the shared files. They open as a tab on the Search page if the user allows it.'));
}
function clientDetails(hash) {
  var d = dialog(T('Client Details'));
  every(d.body, 4000, function () {
    return api('clients.get', { hash: hash }).then(function (r) {
      d.body.innerHTML = facts([
        [T('User Name'), r.userName], [T('Client'), r.software],
        [T('User hash'), r.userHash], ['ID', r.hasLowID ? 'LowID' : 'HighID'],
        [T('Country'), country(r.country) || '—', true], [T('Server'), r.serverAddr ? r.serverAddr + ':' + r.serverPort : '—'],
        [T('Identity'), IDENT[r.identity] || ''], [T('Kad'), r.kadPort ? 'v' + r.kadVersion + ' / ' + r.kadPort : '—'],
        [T('Origin'), ORIGIN[r.origin] || ''], [T('Connected'), yes(r.connected)],
        [T('Requested file'), r.reqFileName || '—'], [T('Uploading file'), r.uploadFileName || '—'],
        [T('Download'), rate(r.downDatarate) || r.downloadState], [T('Upload'), rate(r.upDatarate) || r.uploadState],
        [T('Downloaded (session)'), size(r.sessionDown)], [T('Uploaded (session)'), size(r.sessionUp)],
        [T('Downloaded (total)'), size(r.creditDown)], [T('Uploaded (total)'), size(r.creditUp)],
        [T('Credit Ratio'), (+r.creditRatio || 1).toFixed(2)], [T('Score'), num(r.queueScore)],
        [T('Rating'), num(r.queueRating)], [T('Queue Rank'), r.remoteQueueFull ? T('Queue full') : r.remoteQueueRank || '—'],
        [T('File rating'), stars(r.fileRating)], [T('Comment'), r.fileComment || '—']
      ]);
    }, function (e) { if (!d.body.innerHTML) d.body.innerHTML = note(e.message); });
  });
}

// --- file details ----------------------------------------------------------------------------

var STATUS = { downloading: T('Downloading'), paused: T('Paused'), stopped: T('Stopped'), complete: T('Complete'), error: T('Error'), hashing: T('Hashing') };
function partsBar(map) {
  if (!map || !map.length) return '';
  // neighbours of one kind in one rectangle: a 200 GB file has 20000 parts
  var n = map.length, out = '', from = 0;
  function colour(v) { return v === 0 ? '#0AAC23' : v === 255 ? '#FFC412' : v === 1 ? '#EB6263' : 'rgb(0,' + Math.max(70, 190 - Math.min(v - 1, 10) * 12) + ',255)'; }
  for (var i = 1; i <= n; i++) {
    if (i < n && map[i] === map[from]) continue;
    out += '<rect x="' + from + '" y="0" width="' + (i - from) + '" height="1" fill="' + colour(map[from]) + '"/>';
    from = i;
  }
  var have = map.filter(function (v) { return v === 0; }).length, none = map.filter(function (v) { return v === 1; }).length;
  var text = emqFmt(T('%1 of %2 parts complete, %3 without a source'), have, n, none);
  return '<svg class="ui-parts" viewBox="0 0 ' + n + ' 1" preserveAspectRatio="none" role="img" aria-label="' + esc(text) + '">' + out + '</svg>'
    + '<div class="ui-legend"><i style="background:#0AAC23"></i>' + esc(T('Complete')) + '<i style="background:#FFC412"></i>' + esc(T('Downloading')) + '<i style="background:rgb(0,130,255)"></i>' + esc(T('Available')) + '<i style="background:#EB6263"></i>' + esc(T('No source')) + '<span>' + esc(text) + '</span></div>';
}
function mediaFacts(m) {
  var r = [];
  if (!m) return r;
  if (m.title) r.push([T('Title'), m.title]);
  if (m.artist) r.push([T('Artist'), m.artist]);
  if (m.album) r.push([T('Album'), m.album]);
  if (m.length) r.push([T('Length'), dur(m.length)]);
  if (m.bitrate) r.push([T('Bitrate'), m.bitrate + ' kbit/s']);
  if (m.codec) r.push([T('Codec'), m.codec]);
  return r;
}
function namesTab(d, hash, take) {
  return { id: 'names', label: T('File Names'), draw: function (p) {
    var rowsNow = d.info ? d.info.sourceNames : [];
    grid(p, 'detail-names', [
      { label: T('File Name'), cls: 'left', v: function (r) { return r.name; } },
      { label: T('Sources'), v: function (r) { return r.count; } }
    ], rowsNow, {
      menu: ADMIN && function (r) { return [
        { icon: 'l_rename', label: T('Use this name'), run: function () { take(r.name); } },
        { icon: 'l_ed2klink', label: T('Copy name'), run: function () { if (navigator.clipboard) navigator.clipboard.writeText(r.name); } }]; }
    });
  } };
}
function commentsTab(d, hash) {
  return { id: 'comments', label: T('Comments'), draw: function (p) {
    var i = d.info || { comments: [] };
    p.innerHTML = '<div class="ui-own"></div><div class="ui-list"></div>';
    var own = $('.ui-own', p);
    if (ADMIN) {
      own.innerHTML = '<form class="ui-inline"' + (i.canComment ? '' : ' hidden') + '><label>' + esc(T('Your rating')) + ' <select name="rating">' + [0, 1, 2, 3, 4, 5].map(function (r) { return '<option value="' + r + '"' + (r === i.myRating ? ' selected' : '') + '>' + esc(stars(r)) + '</option>'; }).join('') + '</select></label>'
        + ' <input type="text" name="comment" maxlength="128" size="40" aria-label="' + esc(T('Your comment')) + '" placeholder="' + esc(T('Your comment')) + '" value="' + esc(i.myComment || '') + '"> <button type="submit">' + esc(T('Save')) + '</button></form>'
        + '<button type="button" class="ui-kad"' + (i.kadConnected && !i.notesSearchRunning ? '' : ' disabled') + '>' + esc(i.notesSearchRunning ? T('Kad search in progress…') : T('Get from Kad')) + '</button>';
      $('form', own).onsubmit = function (e) {
        e.preventDefault();
        run('shared.edit', { hash: hash, comment: e.target.elements.comment.value, rating: +e.target.elements.rating.value }, T('Saved.')).then(function () { d.load(); });
      };
      $('.ui-kad', own).onclick = function () { run('kad.notes', { hash: hash, name: i.fileName }, T('Kad is asked for comments; they appear here.')).then(function () { d.load(); }); };
    }
    grid($('.ui-list', p), 'detail-comments', [
      { label: T('User Name'), cls: 'left', v: function (r) { return r.userName; } },
      { label: T('Rating'), v: function (r) { return r.rating; }, t: function (r) { return stars(r.rating); } },
      { label: T('Comment'), cls: 'left', v: function (r) { return r.comment; } }
    ], i.comments, { empty: T('No comments.') });
  } };
}
// The shell both detail views share: loads, then redraws the open tab unless it is being used.
function fileDialog(title, hash, op, list) {
  var d = dialog(title, true), t = null, busy = false;
  d.load = function () {
    if (busy) return Promise.resolve();
    busy = true;
    return api(op, { hash: hash }).then(function (j) {
      var first = !d.info;
      d.info = j; busy = false;
      if (first) { t = tabs(d.body, op, list(d)); return; }
      var p = t.pane(), a = document.activeElement;
      if (a && p.contains(a) && /INPUT|SELECT|TEXTAREA/.test(a.tagName)) return;
      var cur = list(d).find(function (x) { return x.id === p.dataset.tab; });
      if (cur && cur.live !== false) cur.draw(p);
    }, function (e) { busy = false; if (!d.info) d.body.innerHTML = note(e.message); });
  };
  d.body.innerHTML = note(T('Loading…'));
  every(d.body, 4000, d.load);
  return d;
}
function rename(op, hash, name, then) {
  ask(T('Rename'), [{ name: 'name', label: T('File Name'), value: name, max: 255, req: true }], T('Rename'), function (o) {
    return run(op, { hash: hash, name: o.name.trim() }, T('Renamed.')).then(function (j) { if (j && then) then(); return j; });
  });
}
function takeName(op, d, hash) { return function (n) { run(op, { hash: hash, name: n }, T('Renamed.')).then(function () { d.load(); }); }; }

function downloadDetails(hash, tab) {
  if (tab) sset('tab:downloads.details', tab, true);
  fileDialog(T('Download Details'), hash, 'downloads.details', function (d) {
    var list = [
      { id: 'general', label: T('Details'), draw: function (p) {
        var i = d.info;
        p.innerHTML = '<div class="un-details-title">' + esc(i.fileName) + '</div>' + partsBar(i.partMap) + facts([
          [T('Size'), size(i.fileSize) + ' (' + num(i.fileSize) + ')'], [T('Status'), STATUS[i.status] || T('Waiting')],
          [T('Completed'), size(i.completedSize) + ' (' + (+i.percentCompleted).toFixed(1) + '%)'], [T('Speed'), rate(i.datarate) || '—'],
          [T('Parts'), i.partCount + ' (' + emqFmt(T('%1 available'), i.availablePartCount) + ')'], [T('Remaining'), i.remainingTime > 0 ? dur(i.remainingTime) : '—'],
          [T('Sources'), i.sourceCount + ' (' + emqFmt(T('%1 transferring'), i.transferringSrcCount) + ')'], [T('Useful sources'), i.validSourceCount],
          [T('No needed parts'), i.noNeededPartsCount], [T('Asked for another file'), i.a4afSourceCount],
          [T('Added'), date(i.added)], [T('Time active'), dur(i.activeSeconds)],
          [T('Last received'), date(i.lastReceived)], [T('Last seen complete'), date(i.lastSeenComplete)],
          [T('Gained by compression'), size(i.compressionGain)], [T('Lost to corruption'), size(i.corruptionLoss)],
          [T('Parts saved by recovery'), i.recoveredParts], [T('Part file'), i.partMetFile],
          [T('Hash'), i.hash], ['AICH', i.aichHash || '—']
        ].concat(mediaFacts(i.media)))
          + (ADMIN ? '<div class="ui-inline"><button type="button" data-do="rename">' + esc(T('Rename…')) + '</button> <button type="button" data-do="toThis">' + esc(T('Get all A4AF sources here')) + '</button> <button type="button" data-do="toOthers">' + esc(T('Give sources to other files')) + '</button> <button type="button" data-do="link">' + esc(T('Copy ED2K Link')) + '</button></div>' : '');
        $$('[data-do]', p).forEach(function (b) { b.onclick = function () {
          var w = b.dataset.do;
          if (w === 'rename') rename('downloads.edit', hash, i.fileName, d.load);
          else if (w === 'link') { if (navigator.clipboard) navigator.clipboard.writeText(i.ed2kLink); }
          else a4af(hash, { direction: w });
        }; });
      } }
    ];
    if (ADMIN) list.push({ id: 'sources', label: T('Sources'), draw: function (p) {
      read('downloads.sources', { hash: hash, limit: 1000 }).then(function (j) {
        if (!j || !p.isConnected) return;
        grid(p, 'detail-sources', clientCols(['name', 'soft', 'down', 'tdown', 'rank', 'tup']), j.items, {
          status: function (r) { return r.a4af ? ['a4af', T('Asked for another file')] : [r.downloadState, r.downloadState]; },
          empty: T('No sources.'),
          menu: function (r) { return clientMenu(r, r.a4af ? [{ icon: 'l_dndoublearrow', label: T('Swap to this file'), run: function () { a4af(hash, { client: r.userHash }); } }, null] : []); }
        });
      });
    } });
    list.push(namesTab(d, hash, takeName('downloads.edit', d, hash)), commentsTab(d, hash));
    return list;
  });
}
function a4af(hash, args) {
  args.hash = hash;
  return run('downloads.a4af', args, function (j) { return emqFmt(T('%1 source(s) moved.'), j.moved); });
}
function sharedDetails(hash, tab) {
  if (tab) sset('tab:shared.details', tab, true);
  fileDialog(T('Shared File Details'), hash, 'shared.details', function (d) {
    return [{ id: 'general', label: T('Details'), draw: function (p) {
      var i = d.info;
      p.innerHTML = '<div class="un-details-title">' + esc(i.fileName) + '</div>' + facts([
        [T('Size'), size(i.fileSize) + ' (' + num(i.fileSize) + ')'], [T('Hash'), i.hash],
        [T('Requests'), num(i.requests) + ' (' + num(i.allTimeRequests) + ')'], [T('Accepted'), num(i.accepts) + ' (' + num(i.allTimeAccepts) + ')'],
        [T('Transferred'), size(i.transferred) + ' (' + size(i.allTimeTransferred) + ')'], [T('Complete Sources'), num(i.completeSources)]
      ].concat(mediaFacts(i.media))) + note(T('In brackets: all time.'))
        + (ADMIN && !i.isPartFile ? '<div class="ui-inline"><label>' + esc(T('Priority')) + ' <select>' + prioOptions(i.isAutoUpPriority ? 'auto' : i.upPriority) + '</select></label> <button type="button">' + esc(T('Rename…')) + '</button></div>' : '');
      var s = $('select', p);
      if (s) s.onchange = function () { run('shared.edit', { hash: hash, priority: s.value }, T('Saved.')); s.blur(); };
      var b = $('.ui-inline button', p);
      if (b) b.onclick = function () { rename('shared.edit', hash, i.fileName, d.load); };
    } }, namesTab(d, hash, takeName('shared.edit', d, hash)), commentsTab(d, hash)];
  });
}
var UP_PRIO = [['veryLow', T('Very Low')], ['low', T('Low')], ['normal', T('Normal')], ['high', T('High')], ['veryHigh', T('Release')], ['auto', T('Auto')]];
function prioOptions(cur) { return UP_PRIO.map(function (p) { return '<option value="' + p[0] + '"' + (p[0] === cur ? ' selected' : '') + '>' + esc(p[1]) + '</option>'; }).join(''); }

// The page's own row menus gain the new entries.
function extend(name, items) {
  var base = window[name];
  window[name] = function (e) {
    base.apply(this, arguments);
    var more = items.apply(this, arguments);
    if (!activeMenu || !more.length) return;
    var m = activeMenu;
    fill(m, [null].concat(more));
    showMenu(e, m);   // placed again: it grew
  };
}
extend('downmenu', function (e, hash) {
  if (hash.length !== 32) return [];
  return [{ icon: 'l_info', label: T('Details…'), run: function () { downloadDetails(hash, 'general'); } },
    ADMIN && { icon: 'l_sources_10', label: T('Sources…'), run: function () { downloadDetails(hash, 'sources'); } },
    { icon: 'l_comments', label: T('Comments…'), run: function () { downloadDetails(hash, 'comments'); } },
    ADMIN && { icon: 'l_rename', label: T('Rename…'), run: function () { api('downloads.details', { hash: hash }).then(function (i) { rename('downloads.edit', hash, i.fileName); }, function (x) { toast(x.message, true); }); } },
    ADMIN && { icon: 'l_dndoublearrow', label: T('Get all A4AF sources here'), run: function () { a4af(hash, { direction: 'toThis' }); } }];
});
extend('sharedmenu', function (e, link, hash) {
  if (hash.length !== 32) return [];
  return [{ icon: 'l_info', label: T('Details…'), run: function () { sharedDetails(hash, 'general'); } },
    { icon: 'l_comments', label: T('Comments…'), run: function () { sharedDetails(hash, 'comments'); } }].concat(ADMIN ? [
    { icon: 'l_rename', label: T('Rename…'), run: function () { api('shared.details', { hash: hash }).then(function (i) { rename('shared.edit', hash, i.fileName); }, function (x) { toast(x.message, true); }); } }, null]
    .concat(UP_PRIO.map(function (p) { return { icon: p[0] === 'low' || p[0] === 'high' ? p[0] : 'l_none', label: emqFmt(T('Priority: %1'), p[1]), run: function () { run('shared.edit', { hash: hash, priority: p[0] }); } }; })) : []);
});
extend('servermenu', function (e, ip, port) {
  var tr = e.currentTarget && e.currentTarget.dataset ? e.currentTarget : null, off = tr && tr.dataset.disabled === '1';
  return ADMIN ? [{ icon: off ? 'l_resume' : 'l_stop', label: off ? T('Enable') : T('Disable'), run: function () { run('servers.edit', { address: ip, port: +port, enabled: !!off }, T('Saved.')); } }] : [];
});

// --- pages -----------------------------------------------------------------------------------

function bar(sel, buttons) {
  var host = $(sel);
  if (!host || !ADMIN) return;
  host.hidden = false;
  buttons.forEach(function (b) {
    var x = document.createElement('button');
    x.type = 'button'; x.innerHTML = ic(b[0]) + esc(b[1]); x.onclick = b[2];
    host.appendChild(x); host.appendChild(document.createTextNode(' '));
  });
}

var PAGES = {};

PAGES.transfer = function () {
  bar('#ui-transfer', [['l_category', T('Categories…'), categories], ['l_users', T('Clients'), function () { location.href = '?w=clients'; }]]);
};

function categories() {
  var d = dialog(T('Categories'), true);
  function load() {
    return api('categories.list', { limit: 1000 }).then(function (j) {
      d.body.innerHTML = '<div class="ui-list"></div><div class="ui-inline"><button type="button">' + esc(T('New category…')) + '</button></div>';
      var items = j.items.map(function (c, i) { c.index = c.index == null ? i : c.index; return c; });
      grid($('.ui-list', d.body), 'categories', [
        { label: T('Name'), cls: 'left', v: function (c) { return c.title || T('All'); } },
        { label: T('Incoming folder'), cls: 'left', v: function (c) { return c.incoming || ''; } },
        { label: T('Sort in automatically'), cls: 'left opt', v: function (c) { return c.autocat || ''; } },
        { label: T('Comment'), cls: 'left opt', v: function (c) { return c.comment || ''; } }
      ], items, { menu: function (c) {
        return c.index < 1 ? [] : [{ icon: 'l_options', label: T('Edit…'), run: function () { edit(c); } },
          { icon: 'l_remove', label: T('Delete'), ask: T('Delete this category? Its downloads move to the default category.'), run: function () { run('categories.remove', { index: c.index, confirm: true }, T('Deleted.')).then(load); } }];
      } });
      $('.ui-inline button', d.body).onclick = function () { edit(null); };
    }, function (e) { d.body.innerHTML = note(e.message); });
  }
  function edit(c) {
    ask(c ? T('Edit Category') : T('New Category'), [
      { name: 'title', label: T('Name'), value: c && c.title, max: 100, req: true },
      { name: 'incoming', label: T('Incoming folder (empty: the usual one)'), value: c && c.incoming, max: 4096 },
      { name: 'autocat', label: T('Sort in automatically (parts of the name, separated by |)'), value: c && c.autocat, max: 1000 },
      { name: 'comment', label: T('Comment'), value: c && c.comment, max: 1000 }
    ], T('Save'), function (o) {
      if (c) o.index = c.index;
      return run(c ? 'categories.edit' : 'categories.add', o, T('Saved.')).then(function (j) { if (j) load(); return j; });
    });
  }
  load();
}

PAGES.clients = function () {
  var host = $('#ui-clients');
  if (!host) return;
  if (!ADMIN) { host.innerHTML = note(T('Only the administrator sees other users.')); return; }
  function view(op, cols, opts) {
    return function (p) {
      p.innerHTML = '<div class="ui-note"></div><div class="ui-list"></div>';
      every(p, 4000, function () {
        return read(op, { limit: 1000 }).then(function (j) {
          if (!j || !p.isConnected) return;
          var n = j.total == null ? j.items.length : j.total, s = j.summary;
          $('.ui-note', p).textContent = emqFmt(T('%1 client(s)'), num(n)) + (n > j.items.length ? ' — ' + emqFmt(T('the first %1 are listed'), num(j.items.length)) : '')
            + (s && s.waitingUserCount != null ? ' — ' + emqFmt(T('%1 waiting'), num(s.waitingUserCount)) : '');
          grid($('.ui-list', p), 'clients-' + op.replace('.', '-'), clientCols(cols), j.items, opts);
        });
      });
    };
  }
  var menuOf = function (r) { return clientMenu(r); };
  tabs(host, 'clients', [
    { id: 'uploading', label: T('Uploading'), draw: view('uploads.list', ['name', 'soft', 'file', 'up', 'tup', 'tdown', 'wait'], { menu: menuOf, empty: T('Nobody is uploading from you.') }) },
    { id: 'queue', label: T('On Queue'), draw: view('uploads.queue', ['name', 'soft', 'file', 'score', 'rating', 'wait', 'tup', 'tdown'], { menu: menuOf, empty: T('The upload queue is empty.'), status: function (r) { return r.isBanned ? ['banned', T('Banned')] : r.isFriend ? ['friend', T('Friend')] : ['waiting', T('Waiting')]; } }) },
    { id: 'known', label: T('Known Clients'), draw: view('clients.list', ['country', 'name', 'soft', 'ident', 'origin', 'file', 'down', 'up', 'tdown', 'tup', 'ratio'], { menu: menuOf, status: function (r) { return r.isBanned ? ['banned', T('Banned')] : r.connected ? ['connected', T('Connected')] : ['idle', T('Not connected')]; } }) }
  ]);
};

PAGES.shared = function () {
  bar('#ui-shared', [
    ['l_shared', T('Shared folders…'), sharedFolders],
    ['l_reboot', T('Reload'), function () { run('shared.reload', {}, T('The shared folders are read again.')); }]]);
};
function sharedFolders() {
  api('shared.directories').then(function (j) {
    var d = ask(T('Shared Folders'), [{ name: 'dirs', label: T('One folder per line, as the computer running the core names it'), type: 'textarea', value: j.directories.join('\n') }], T('Save'), function (o) {
      return run('shared.setDirectories', { directories: o.dirs.split(/\r?\n/).map(function (x) { return x.trim(); }).filter(Boolean) }, T('Saved. New files are hashed, which can take a while.'));
    });
    d.body.insertAdjacentHTML('beforeend', note(T('Always shared:') + ' ' + [j.incomingDir].concat(j.tempDirs).join(', ')));
  }, function (e) { toast(e.message, true); });
}

PAGES.server = function () {
  bar('#ui-server', [
    ['l_add', T('Add server…'), function () {
      ask(T('Add Server'), [{ name: 'address', label: T('Address'), req: true, max: 255 }, { name: 'port', label: T('Port'), type: 'number', min: 1, max: 65535, req: true }, { name: 'name', label: T('Name'), max: 255 }], T('Add'), function (o) {
        var a = { address: o.address.trim(), port: +o.port };
        if (o.name.trim()) a.name = o.name.trim();
        return run('servers.add', a, T('Server added.'));
      });
    }],
    ['l_getflc', T('Update list from URL…'), function () {
      ask(T('Update the server list'), [{ name: 'url', label: T('Address of a server.met'), type: 'url', value: 'https://', req: true }], T('Update'), function (o) {
        return run('servers.import', { url: o.url.trim() }, T('The server list was updated.'));
      });
    }]]);
};

PAGES.sinfo = function () {
  var host = $('#ui-servermsg');
  if (!host || !ADMIN) return;
  host.innerHTML = '<div class="section-header">' + esc(T('Server Messages')) + '</div><div class="log-box ui-log" tabindex="0"></div>';
  var box = $('.ui-log', host), since = 0;
  every(host, 5000, function () {
    return read('servers.messages', { since: since }).then(function (j) {
      if (!j || !j.items.length) return;
      since = j.items[j.items.length - 1].id;
      append(box, j.items.map(function (m) { var x = document.createElement('div'); x.textContent = m.text; return x; }));
    });
  });
};
// Adds lines, follows the end unless the reader scrolled up, keeps 2000.
function append(box, nodes) {
  var end = box.scrollHeight - box.scrollTop - box.clientHeight < 8;
  nodes.forEach(function (n) { box.appendChild(n); });
  while (box.childElementCount > 2000) box.firstElementChild.remove();
  if (end) box.scrollTop = box.scrollHeight;
}

PAGES.log = PAGES.debuglog = function () {
  var host = $('#ui-log'), dbg = curPage() === 'debuglog';
  if (!host || !ADMIN) return;
  var old = $('[data-live="log"],[data-live="debuglog"]');
  if (old) { old.closest('table').hidden = true; old.removeAttribute('data-live'); }
  host.innerHTML = '<div class="filterbar"><label>' + esc(T('Level')) + ' <select class="ui-level"><option value="debug">' + esc(T('Debug')) + '</option><option value="info">' + esc(T('Info')) + '</option><option value="warning">' + esc(T('Warning')) + '</option><option value="error">' + esc(T('Error')) + '</option></select></label> <input type="search" placeholder="' + esc(T('Filter')) + '" aria-label="' + esc(T('Filter')) + '"> <button type="button">' + esc(T('Clear view')) + '</button></div><div class="log-box ui-log" tabindex="0"></div>';
  var level = $('.ui-level', host), text = $('input', host), box = $('.ui-log', host), since = 0, gen = 0;
  level.value = sget('loglevel:' + curPage()) || (dbg ? 'debug' : 'info');
  function match(x) { x.hidden = !!text.value && x.textContent.toLowerCase().indexOf(text.value.toLowerCase()) < 0; }
  function load() {
    var mine = gen;
    return read('logs.list', { since: since, limit: 1000, level: level.value }).then(function (j) {
      if (!j || mine !== gen) return;
      if (j.lastId != null && j.lastId < since) { since = 0; box.innerHTML = ''; return; }   // the core started again
      if (j.lastId) since = j.lastId;
      append(box, j.items.map(function (r) {
        var x = document.createElement('div');
        x.className = 'ui-log-' + r.severity;
        x.textContent = new Date(r.timestamp * 1000).toLocaleTimeString() + '  ' + (r.severity === 'info' ? '' : '[' + r.severity + '] ') + r.message;
        match(x);
        return x;
      }));
    });
  }
  level.onchange = function () { sset('loglevel:' + curPage(), level.value); since = 0; gen++; box.innerHTML = ''; load(); };
  text.oninput = function () { [].forEach.call(box.children, match); };
  $('button', host).onclick = function () { box.innerHTML = ''; };
  every(host, 3000, load);
};

PAGES.kad = function () {
  var host = $('#ui-kad');
  if (!host) return;
  host.innerHTML = '<div class="ui-facts"></div><div class="ui-list"></div>';
  bar('#ui-kadbar', [
    ['l_connect', T('Bootstrap…'), function () {
      ask(T('Bootstrap from a known client'), [{ name: 'host', label: T('Address'), req: true, max: 255 }, { name: 'port', label: T('UDP port'), type: 'number', min: 1, max: 65535, req: true }], T('Connect'), function (o) {
        return run('kad.bootstrap', { host: o.host.trim(), port: +o.port }, T('Kad contacts the client.'));
      });
    }],
    ['l_getflc', T('Load nodes.dat from URL…'), function () {
      ask(T('Load Kad contacts'), [{ name: 'url', label: T('Address of a nodes.dat'), type: 'url', value: 'https://', req: true }], T('Load'), function (o) {
        return run('kad.importNodes', { url: o.url.trim() }, T('The contacts were loaded.'));
      });
    }]]);
  // what kad.status holds, in plain words; unknown keys are left out
  var LABEL = { running: T('Running'), connected: T('Connected'), firewalled: T('Firewalled'), udpFirewalled: T('UDP firewalled'), lanMode: T('LAN mode'), contactCount: T('Contacts'), users: T('Users'), files: T('Files') };
  every(host, 5000, function () {
    return Promise.all([read('kad.status'), read('kad.stats')]).then(function (a) {
      var all = Object.assign({}, a[1] || {}, a[0] || {});
      $('.ui-facts', host).innerHTML = facts(Object.keys(LABEL).filter(function (k) { return k in all && typeof all[k] !== 'object'; }).map(function (k) {
        return [LABEL[k], typeof all[k] === 'boolean' ? yes(all[k]) : typeof all[k] === 'number' ? num(all[k]) : all[k]];
      }));
    });
  });
  if (ADMIN) every($('.ui-list', host), 15000, function () {
    return read('kad.nodes', { limit: 1000 }).then(function (j) {
      if (!j) return;
      grid($('.ui-list', host), 'kadcontacts', [
        { label: T('Country'), v: function (c) { return c.cc || ''; }, h: function (c) { return country(c.cc); } },
        { label: 'ID', cls: 'left opt', v: function (c) { return c.clientId; } },
        { label: T('UDP Port'), cls: 'opt', v: function (c) { return c.udpPort; } },
        { label: T('TCP Port'), cls: 'opt', v: function (c) { return c.tcpPort; } },
        { label: T('Version'), cls: 'opt', v: function (c) { return c.version; } },
        { label: T('Type'), v: function (c) { return c.type; } },
        { label: T('Verified'), v: function (c) { return c.ipVerified ? 1 : 0; }, t: function (c) { return yes(c.ipVerified); } }
      ], j.items || j.contacts || [], { empty: T('No contacts.') });
    });
  });
};

PAGES.ed3k = function () {
  var host = $('#ui-ed3k');
  if (!host || !ADMIN) return;
  every(host, 15000, function () {
    return read('ed3k.nodes', { limit: 1000 }).then(function (j) {
      if (!j) return;
      grid(host, 'ed3kcontacts', [
        { label: T('Country'), v: function (c) { return c.cc || ''; }, h: function (c) { return country(c.cc); } },
        { label: 'ID', cls: 'left opt', v: function (c) { return c.id; } },
        { label: T('Family'), cls: 'opt', v: function (c) { return c.family * 2 + (c.dual ? 1 : 0); }, t: function (c) { return c.dual ? 'IPv4 + IPv6' : 'IPv' + c.family; } },
        { label: T('Version'), v: function (c) { return c.agent || ''; } },
        { label: T('Distance'), cls: 'left opt', v: function (c) { return c.distance || ''; }, h: function (c) { return '<span title="' + esc(c.distance || '') + '">' + esc((c.distance || '').slice(0, 16)) + '</span>'; } },
        { label: T('Fails'), cls: 'opt', v: function (c) { return c.fails; } },
        { label: T('Next check'), cls: 'opt', v: function (c) { return c.checkInS; }, t: function (c) { return c.checkInS > 0 ? dur(c.checkInS) : T('due'); } }
      ], j.items, { empty: T('No contacts.') });
    });
  });
};

PAGES.messages = function () {
  var peer = new URLSearchParams(location.search).get('peer'), host = $('#ui-chat');
  if (!peer || !host || !ADMIN) return;
  read('friends.list', { limit: 1000 }).then(function (j) {
    var f = j && j.items.find(function (x) { return x.hash.toUpperCase() === peer.toUpperCase(); });
    bar('#ui-chat', [
      ['l_info', T('Details'), function () { clientDetails(peer); }],
      ['l_shared', T('View Shared Files'), function () { browse(peer); }],
      ['l_close', T('End Chat'), function () { run('chat.end', { hash: peer }, T('The chat was ended.')); }]
    ].concat(f ? [['l_friend', f.hasFriendSlot ? T('Take back the friend slot') : T('Give the friend slot'), function () {
      run('friends.edit', { hash: peer, friendSlot: !f.hasFriendSlot }, T('Saved.')).then(function (r) { if (r) location.reload(); });
    }]] : []));
  });
};

// --- search: several at once, each in a tab ----------------------------------------------------

PAGES.search = function () {
  var host = $('#ui-search'), form = $('#srch-form');
  if (!host || !form || !ADMIN) return;
  var old = $('[data-live="search-results"]');
  if (old) { old.hidden = true; old.removeAttribute('data-live'); }
  var more = $('#srch-more');
  if (more) more.hidden = false;
  var cur = +(sget('srch', true) || 0), cats = [], names = {}, list = [], shown = { id: 0, sig: '' };
  try { names = JSON.parse(sget('srchnames', true) || '{}'); } catch (e) { }
  host.innerHTML = '<div class="ui-tabs" role="tablist"></div><div class="bulkbar" hidden></div><div class="ui-note" role="status"></div><div class="ui-list"></div>';
  var tabBar = $('.ui-tabs', host), tools = $('.bulkbar', host), status = $('.ui-note', host), box = $('.ui-list', host), ticked = {};
  read('categories.list', { limit: 1000 }).then(function (j) { cats = j ? j.items : []; drawTools(); });

  form.addEventListener('submit', function (e) {
    e.preventDefault();
    var f = form.elements, q = f.tosearch.value.trim();
    if (!q) return;
    start(q, f.method.value);
  });
  function start(q, type) {
    var f = form.elements, a = { expression: q, type: type };
    ['extension', 'codec', 'title', 'album', 'artist'].forEach(function (k) { if (f[k] && f[k].value.trim()) a[k] = f[k].value.trim(); });
    if (f.type.value) a.fileType = f.type.value;
    var unit = +(f.sizeunit ? f.sizeunit.value : 1048576);
    ['minSize', 'maxSize'].forEach(function (k) { if (f[k] && +f[k].value > 0) a[k] = Math.round(+f[k].value * unit); });
    ['availability', 'completeSources', 'minBitrate', 'minLength'].forEach(function (k) { if (f[k] && +f[k].value > 0) a[k] = Math.round(+f[k].value); });
    var also = ['usenet', 'torrent', 'web'].filter(function (k) { return f[k] && f[k].checked; });
    if (also.length) a.alsoAsk = also;
    return api('search.start', a).then(function (j) {
      names[j.searchID] = q; sset('srchnames', JSON.stringify(names), true);
      select(j.searchID);
      if (j.reason) toast(j.reason);
    }, function (x) { toast(x.message, true); });
  }
  function select(id) { cur = id; sset('srch', String(id), true); ticked = {}; shown = { id: 0, sig: '' }; box.innerHTML = ''; refresh(); }
  var NET = { kad: 'Kad', ed3k: 'ed3k', ed3kLive: 'ed3k', client: T('User') };
  function refresh() {
    return read('search.list', { limit: 1000 }).then(function (j) {
      if (!j) return;
      list = j.items;
      if (!list.some(function (s) { return s.searchID === cur; })) cur = list.length ? list[list.length - 1].searchID : 0;
      var html = list.map(function (s) {
        var name = s.title || names[s.searchID] || s.keyword || '#' + s.searchID;
        return '<span class="un-cattab ui-tab' + (s.searchID === cur ? ' active' : '') + '"><button type="button" role="tab" aria-selected="' + (s.searchID === cur) + '" data-id="' + s.searchID + '">' + esc((NET[s.type] ? NET[s.type] + ': ' : '') + name) + ' (' + num(s.resultCount) + ')' + (s.state === 'running' || s.state === 'queued' ? ' …' : '') + '</button> <button type="button" class="ui-x" data-x="' + s.searchID + '" aria-label="' + esc(T('Close')) + '">×</button></span>';
      }).join('');
      if (tabBar._html !== html) { tabBar.innerHTML = tabBar._html = html; }
      drawTools();
      return cur ? results() : (box.innerHTML = '', status.textContent = '');
    });
  }
  on(tabBar, 'click', '[data-id]', function () { select(+this.dataset.id); });
  on(tabBar, 'click', '[data-x]', function () { api('search.remove', { searchID: +this.dataset.x }).then(refresh, function (e) { toast(e.message, true); }); });

  function drawTools() {
    var s = list.find(function (x) { return x.searchID === cur; });
    tools.hidden = !s;
    var want = (s ? s.state + s.hasMore : '') + cats.length + cur;
    if (!s || tools._want === want) return;
    tools._want = want;
    var active = s.state === 'running' || s.state === 'queued';
    tools.innerHTML = '<button type="button" data-do="get">' + esc(T('Download')) + '</button>'
      + ' <select aria-label="' + esc(T('Category')) + '">' + cats.map(function (c, i) { return '<option value="' + i + '">' + esc(i ? c.title : T('No category')) + '</option>'; }).join('') + '</select>'
      + ' <label><input type="checkbox" class="ui-paused"> ' + esc(T('Add paused')) + '</label>'
      + (active ? ' <button type="button" data-do="stop">' + esc(T('Stop')) + '</button>' : '')
      + (s.hasMore ? ' <button type="button" data-do="more">' + esc(T('More')) + '</button>' : '')
      + ' <button type="button" data-do="closeall">' + esc(T('Close All')) + '</button>';
  }
  on(tools, 'click', '[data-do]', function () {
    var w = this.dataset.do;
    if (w === 'stop' || w === 'more') api('search.' + w, { searchID: cur }).then(refresh, function (e) { toast(e.message, true); });
    else if (w === 'closeall') { if (confirm(T('Close all searches?'))) Promise.all(list.map(function (s) { return read('search.remove', { searchID: s.searchID }); })).then(refresh); }
    else download(Object.keys(ticked));
  });
  function download(hashes) {
    if (!hashes.length) { toast(T('Tick one or more rows first.'), true); return; }
    var cat = +($('select', tools) || {}).value || 0, paused = ($('.ui-paused', tools) || {}).checked, ok = 0, had = 0, bad = '';
    // one after the other: a ticked page of results is no burst of requests
    hashes.reduce(function (p, h) {
      return p.then(function () {
        var a = { searchID: cur, hash: h, category: cat, withMeta: true };
        if (paused) a.paused = true;
        return api('search.download', a).then(function (j) { if (j.alreadyQueued) had++; else ok++; }, function (e) { bad = e.message; });
      });
    }, Promise.resolve()).then(function () {
      ticked = {}; $$('input[type=checkbox]', box).forEach(function (c) { c.checked = false; });
      toast(emqFmt(T('%1 download(s) added'), ok) + (had ? ', ' + emqFmt(T('%1 already there'), had) : ''));
      if (bad) toast(bad, true);
    });
  }
  function linkOf(r) { return r.metaKind ? '' : 'ed2k://|file|' + encodeURIComponent(r.fileName) + '|' + r.fileSize + '|' + r.hash.toUpperCase() + '|/'; }
  function results() {
    var id = cur;
    return read('search.results', { searchID: id, limit: 1000, withMeta: true }).then(function (j) {
      if (!j || id !== cur) return;
      status.textContent = (j.error ? j.error + ' ' : '') + (j.reason ? j.reason + ' ' : '') + emqFmt(T('%1 result(s)'), num(j.total)) + (j.total > j.items.length ? ' — ' + emqFmt(T('the first %1 are listed'), num(j.items.length)) : '');
      var sig = id + ':' + j.total + ':' + j.items.reduce(function (s, r) { return s + r.sourceCount; }, 0);
      if (shown.sig === sig) return;   // nothing new: the rows keep their place
      shown = { id: id, sig: sig };
      grid(box, 'searchtabs', [
        { label: '', cls: 'chk', h: function (r) { return '<input type="checkbox" value="' + esc(r.hash) + '"' + (ticked[r.hash] ? ' checked' : '') + ' aria-label="' + esc(T('Download')) + '">'; } },
        { label: T('File Name'), cls: 'left', v: function (r) { return r.fileName; } },
        { label: T('Network'), cls: 'opt', v: function (r) { return { nzb: 'Usenet', torrent: 'Torrent', web: 'Web', container: 'Web', ed3k: 'ed3k' }[r.metaKind] || (r.isKadResult ? 'Kad' : 'eD2K'); } },
        { label: T('Size'), cls: 'right', v: function (r) { return r.fileSize; }, t: function (r) { return size(r.fileSize); } },
        { label: T('Sources'), v: function (r) { return r.metaSeeders != null ? r.metaSeeders : r.sourceCount; } },
        { label: T('Complete Sources'), cls: 'opt', v: function (r) { return r.completeSourceCount; } },
        { label: T('Seen Before'), cls: 'opt', v: function (r) { return r.seenBefore ? 1 : 0; }, t: function (r) { return r.seenBefore ? yes(true) : ''; } }
      ], j.items, {
        id: function (r) { return r.hash; },
        empty: T('No results yet.'),
        menu: function (r) {
          return [{ icon: 'arrow_down', label: T('Download'), run: function () { download([r.hash]); } },
            linkOf(r) && { icon: 'l_ed2klink', label: T('Copy ED2K Link'), run: function () { if (navigator.clipboard) navigator.clipboard.writeText(linkOf(r)); } },
            r.magnet && { icon: 'h_torrent', label: T('Copy Magnet Link'), run: function () { if (navigator.clipboard) navigator.clipboard.writeText(r.magnet); } },
            !r.metaKind && { icon: 'l_search', label: T('Search for related files'), run: function () {
              api('search.start', { expression: 'related::' + r.hash, type: 'ed2kServer' }).then(function (s) { names[s.searchID] = emqFmt(T('Related to %1'), r.fileName); sset('srchnames', JSON.stringify(names), true); select(s.searchID); }, function (e) { toast(e.message, true); });
            } }];
        }
      });
    });
  }
  box.addEventListener('change', function (e) { if (e.target.type === 'checkbox') { if (e.target.checked) ticked[e.target.value] = 1; else delete ticked[e.target.value]; } });
  every(host, 3000, refresh);
  document.addEventListener('emq:push', refresh);
};

// --- statistics: the desktop window's tree -----------------------------------------------------

PAGES.stats = function () {
  var host = $('#ui-stats');
  if (!host) return;
  var open = {};
  try { open = JSON.parse(sget('statsopen', true) || '{"t":1,"c":1}'); } catch (e) { }
  // wire name → label, as the desktop tree names them
  var NAMES = { Emule: 'eMule', EDHybrid: 'eD Hybrid', EDonkey: 'eDonkey', AMule: 'aMule', MLdonkey: 'MLdonkey', Shareaza: 'Shareaza', EMCompat: 'eM Compat', EmuleQt: 'eMuleQt', URL: 'URL' };
  function B(label, v) { return [label, size(v)]; }
  function N(label, v) { return [label, num(v)]; }
  function D(label, v) { return [label, dur(v)]; }
  function K(label, v) { return [label, (+v || 0).toFixed(2) + ' ' + T('KB/s')]; }
  function overhead(s, p, pk) {
    return { id: p, label: T('Overhead'), rows: [['Total', T('Total')], ['FileReq', T('File Requests')], ['SrcExch', T('Source exchange')], ['Server', T('Server')], ['Kad', 'Kad']].map(function (x) {
      var pkts = s[p + x[0] + (x[0] === 'Total' ? pk : 'Pkt')];
      return [x[1], size(s[p + x[0]]) + ' (' + emqFmt(T('%1 packets'), num(pkts)) + ')'];
    }) };
  }
  function perClient(s, id, prefix) {
    var v = Object.keys(NAMES).map(function (k) { return [NAMES[k], +s[prefix + k] || 0]; }), total = v.reduce(function (a, b) { return a + b[1]; }, 0);
    return { id: id, label: T('By Client'), rows: v.filter(function (x) { return x[1] > 0; }).map(function (x) { return [x[0], size(x[1]) + ' (' + pct(x[1], total) + ')']; }) };
  }
  function ports(id, a, b) { return { id: id, label: T('By Port'), rows: [B(T('Default port (4662)'), a), B(T('Other ports'), b)] }; }
  function tree(s) {
    var upR = s.sessionSentBytes, downR = s.sessionReceivedBytes, c = s.clientCensus || {};
    var ratio = function (u, d) { return d > 0 && u > 0 ? (u >= d ? (u / d).toFixed(2) + ' : 1' : '1 : ' + (d / u).toFixed(2)) : '—'; };
    return [
      { id: 't', label: T('Transfer'), rows: [[T('Session UL:DL Ratio'), ratio(upR, downR)], [T('Cumulative UL:DL Ratio'), ratio(s.cumTotalUp, s.cumTotalDown)]], kids: [
        { id: 'us', label: T('Uploads: session'), rows: [B(T('Uploaded'), upR), B(T('To friends'), s.sessionSentBytesToFriend), B(T('From complete files'), s.sesUpFromFile), B(T('From part files'), s.sesUpFromPartfile), N(T('Active uploads'), s.upActive), N(T('Waiting'), s.upWaiting), N(T('Successful'), s.upSuccessful), N(T('Failed'), s.upFailed), D(T('Average time'), s.upAvgTime), K(T('Average speed'), s.avgUpSession), K(T('Highest speed'), s.maxUp)],
          kids: [perClient(s, 'usc', 'sesUp'), ports('usp', s.sesUpPort4662, s.sesUpPortOther), overhead(s, 'upOverhead', 'Packets')] },
        { id: 'uc', label: T('Uploads: all time'), rows: [B(T('Uploaded'), s.cumTotalUp), B(T('To friends'), s.cumTotalUpFriend), N(T('Successful'), s.cumUpSuccessful), N(T('Failed'), s.cumUpFailed), D(T('Average time'), s.cumUpAvgTime), K(T('Average speed'), s.cumUpAvg), K(T('Highest speed'), s.maxCumUp)],
          kids: [perClient(s, 'ucc', 'cumUp'), ports('ucp', s.cumUpPort4662, s.cumUpPortOther), overhead(s, 'cumUpOh', 'Pkt')] },
        { id: 'ds', label: T('Downloads: session'), rows: [B(T('Downloaded'), downR), N(T('Completed files'), s.completedDownloads), N(T('Files in the list'), s.downFileCount), N(T('Active downloads'), s.downTransferring), N(T('Found sources'), s.downFoundSources), N(T('Successful'), s.downSuccessful), N(T('Failed'), s.downFailed), B(T('Gained by compression'), s.sesCompressionGain), B(T('Lost to corruption'), s.sesCorruptionLoss), N(T('Parts saved by recovery'), s.sesIchPartsSaved), K(T('Average speed'), s.avgDownSession), K(T('Highest speed'), s.maxDown)],
          kids: [perClient(s, 'dsc', 'sesDown'), ports('dsp', s.sesDownPort4662, s.sesDownPortOther), overhead(s, 'downOverhead', 'Packets')] },
        { id: 'dc', label: T('Downloads: all time'), rows: [B(T('Downloaded'), s.cumTotalDown), N(T('Completed files'), s.cumDownCompletedFiles), N(T('Successful'), s.cumDownSuccessful), N(T('Failed'), s.cumDownFailed), B(T('Gained by compression'), s.cumCompressionGain), B(T('Lost to corruption'), s.cumCorruptionLoss), N(T('Parts saved by recovery'), s.cumIchPartsSaved), K(T('Average speed'), s.cumDownAvg), K(T('Highest speed'), s.maxCumDown)],
          kids: [perClient(s, 'dcc', 'cumDown'), ports('dcp', s.cumDownPort4662, s.cumDownPortOther), overhead(s, 'cumDownOh', 'Pkt')] }
      ] },
      { id: 'c', label: T('Connection'), rows: [N(T('Active connections'), s.connActive), N(T('Most connections'), s.connPeak), [T('Average connections'), (+s.connAverage || 0).toFixed(1)], N(T('Connection limit reached'), s.connMaxReached), N(T('Reconnects'), s.reconnects)],
        kids: [{ id: 'ca', label: T('All time'), rows: [N(T('Most connections'), s.cumConnPeak), N(T('Average connections'), s.cumConnAverage), N(T('Connection limit reached'), s.cumConnMaxLimitReached), N(T('Reconnects'), s.cumConnReconnects)] }] },
      { id: 'tm', label: T('Time'), rows: [D(T('Uptime'), s.uptime), D(T('Transfer time'), s.transferTime), D(T('Upload time'), s.uploadTime), D(T('Download time'), s.downloadTime), D(T('Connected to servers'), s.serverDuration)],
        kids: [{ id: 'tma', label: T('All time'), rows: [D(T('Uptime'), s.cumRunTime), D(T('Transfer time'), s.cumTransferTime), D(T('Upload time'), s.cumUploadTime), D(T('Download time'), s.cumDownloadTime), D(T('Connected to servers'), s.cumServerDuration)] }] },
      { id: 'cl', label: T('Clients'), rows: [N(T('Known clients'), s.knownClients), N(T('Banned'), s.bannedClients), N(T('LowID'), s.lowIDClients), N(T('Filtered'), s.filteredClients), N(T('Identified'), c.identOk), N(T('Identification failed'), c.identFailed), N(T('Problematic'), c.problematic)],
        kids: [{ id: 'cln', label: T('Network'), rows: [N('eD2K', c.netEd2k), N('Kad', c.netKad), N('eD2K + Kad', c.netBoth), N(T('Unknown'), c.netUnknown)] },
          { id: 'cls', label: T('Client Software'), rows: [], kids: (s.clientSoftwareStats || []).map(function (x, i) { return { id: 'cls' + i, label: x.n + ': ' + num(x.c) + ' (' + pct(x.c, s.knownClients) + ')', rows: (x.v || []).slice(0, 30).map(function (v) { return [v.l, num(v.c) + ' (' + pct(v.c, x.c) + ')']; }) }; }) }] },
      { id: 's', label: T('Servers'), rows: [N(T('Working'), s.srvWorking), N(T('Failed'), s.srvFailed), N(T('Total'), s.srvTotal), N(T('Removed'), s.srvDeleted), N(T('Users'), s.srvTotalUsers), N(T('Files'), s.srvTotalFiles), N(T('LowID users'), s.srvLowIDUsers), [T('Occupation'), (+s.srvOccupation || 0).toFixed(2) + '%']] },
      { id: 'f', label: T('Shared Files'), rows: [N(T('Files'), s.sharedCount), B(T('Total size'), s.sharedSize), B(T('Average size'), s.sharedCount ? s.sharedSize / s.sharedCount : 0), B(T('Largest file'), s.sharedLargest), N(T('Being hashed'), s.sharedHashing)] },
      { id: 'd', label: T('Disk Space'), rows: [N(T('Downloads'), s.totalDownCount), B(T('Their size'), s.totalDownSize), B(T('Already downloaded'), s.totalDownDone), B(T('Still to download'), s.totalDownLeft), B(T('Space still needed'), s.totalDownNeeded)].concat(s.freeTempSpace != null ? [B(T('Free space'), s.freeTempSpace)] : []) },
      { id: 'm', label: T('Memory'), rows: [B(T('This core'), s.memProcess), B(T('Highest'), s.memProcessPeak), B(T('Upload buffers'), s.memUploadBuffers), B(T('Download buffers'), s.memDownloadBuffers), B(T('Sockets'), s.memSockets), B(T('Files'), s.memKnownFiles), B(T('Clients'), s.memClients), B(T('Credits'), s.memCredits), B(T('Kad index'), s.memKadIndex), B(T('IP filter'), s.memIpFilter)] }
    ];
  }
  function draw(n) {
    var kids = (n.kids || []).filter(function (k) { return k.rows.length || (k.kids || []).length; });
    return '<details data-id="' + n.id + '"' + (open[n.id] ? ' open' : '') + '><summary>' + esc(n.label) + '</summary><div class="ui-branch">' + n.rows.map(function (r) { return '<div><span>' + esc(r[0]) + '</span><b>' + esc(r[1]) + '</b></div>'; }).join('') + kids.map(draw).join('') + '</div></details>';
  }
  host.innerHTML = '<div class="section-header">' + esc(T('Statistics Tree')) + '</div><div class="ui-tree"></div>';
  var box = $('.ui-tree', host);
  box.addEventListener('toggle', function (e) {
    if (!e.target.dataset.id) return;
    if (e.target.open) open[e.target.dataset.id] = 1; else delete open[e.target.dataset.id];
    sset('statsopen', JSON.stringify(open), true);
  }, true);
  every(box, 6000, function () {
    return read('stats.snapshot').then(function (s) {
      if (!s) return;
      var at = box.contains(document.activeElement) ? document.activeElement.closest('details').dataset.id : null;
      box.innerHTML = tree(s).map(draw).join('');
      if (at) { var x = $('details[data-id="' + at + '"]>summary', box); if (x) x.focus({ preventScroll: true }); }
    });
  });
};

// --- graphs: history with a pointer read-out ----------------------------------------------------

// Categorical slots on the graphs' own dark ground (#000040); order fixed.
var LINE = ['#338CED', '#E76624', '#00A888', '#D28E05'];
PAGES.graphs = function () {
  var host = $('#ui-graphs'), old = $('[data-live="graphs"]');
  if (!host) return;
  var G = [
    { title: T('Download'), unit: T('KB/s'), lines: [['downCurrent', T('Current')], ['downAvgTime', T('Running average')], ['downAvgSession', T('Session average')]] },
    { title: T('Upload'), unit: T('KB/s'), lines: [['upCurrent', T('Current')], ['upAvgTime', T('Running average')], ['upAvgSession', T('Session average')], ['upFriend', T('To friends')]] },
    { title: T('Connections'), unit: '', lines: [['connActive', T('Active connections')], ['upActive', T('Active uploads')], ['upTotal', T('Upload slots')], ['downTransferring', T('Active downloads')]] },
    { title: T('Download by network'), unit: T('KB/s'), lines: [['ed3kDown', 'ed3k'], ['btDown', 'BitTorrent'], ['usenetDown', 'Usenet'], ['hosterDown', T('Hoster')]] }
  ];
  var W = 600, H = 120, data = null, seq = 0, epoch = 0, points = +(sget('graphpoints') || 600);
  host.innerHTML = '<div class="filterbar"><label>' + esc(T('Show')) + ' <select>' + [150, 600, 1800, 4096].map(function (n) { return '<option value="' + n + '"' + (n === points ? ' selected' : '') + '></option>'; }).join('') + '</select></label> <label><input type="checkbox"> ' + esc(T('As a table')) + '</label></div>'
    + G.map(function (g, i) {
      return '<figure class="ui-graph" data-g="' + i + '"><figcaption class="graph-title"><span></span><span class="ui-keys">' + g.lines.map(function (l, k) { return '<i style="background:' + LINE[k] + '"></i>' + esc(l[1]) + ' <b></b>'; }).join(' ') + '</span></figcaption>'
        + '<div class="graph-box"><svg class="graph-svg" viewBox="0 0 ' + W + ' ' + H + '" preserveAspectRatio="none" tabindex="0" role="img" aria-label="' + esc(g.title) + '"></svg></div><div class="ui-axis"><span></span><span></span></div></figure>';
    }).join('') + '<div class="ui-gtable table-scroll" hidden></div>';
  var pick = $('select', host), asTable = $('input', host), hover = -1;
  pick.onchange = function () { points = +pick.value; sset('graphpoints', String(points)); seq = 0; data = null; load(); };
  asTable.onchange = draw;
  function span(n) { var s = n * (data ? data.interval : 3); return s >= 7200 ? emqFmt(T('%1 hours'), Math.round(s / 360) / 10) : emqFmt(T('%1 minutes'), Math.max(1, Math.round(s / 60))); }
  function load() {
    return read('stats.history', { since: seq, points: points }).then(function (j) {
      if (!j) return;
      if (!data || j.epoch !== epoch || j.reset) {
        if (seq && j.epoch !== epoch) { seq = 0; epoch = j.epoch; data = null; return load(); }
        data = j;
      } else {
        Object.keys(j.series).forEach(function (k) { data.series[k] = data.series[k].concat(j.series[k]).slice(-points); });
        data.interval = j.interval;
      }
      epoch = j.epoch; seq = j.seq;
      if (old) { old.hidden = true; old.removeAttribute('data-live'); old = null; }
      $$('option', pick).forEach(function (o) { o.textContent = span(+o.value); });
      draw();
    });
  }
  function nice(v) { var p = Math.pow(10, Math.floor(Math.log10(Math.max(v, 1)))); return [1, 2, 5, 10].map(function (m) { return m * p; }).find(function (m) { return m >= v; }) || 10 * p; }
  function draw() {
    if (!data) return;
    var time = data.series.timestamp, n = time.length;
    G.forEach(function (g, gi) {
      var fig = $('[data-g="' + gi + '"]', host), svg = $('svg', fig), top = 0;
      g.lines.forEach(function (l) { data.series[l[0]].forEach(function (v) { if (v > top) top = v; }); });
      top = nice(top); g.top = top;
      // under 1 px per sample a column's highest value stands for it: a peak does not vanish
      var step = Math.max(1, Math.ceil(n / W)), x = function (i) { return n < 2 ? 0 : i * W / (n - 1); };
      svg.innerHTML = [.25, .5, .75].map(function (f) { return '<line x1="0" x2="' + W + '" y1="' + H * f + '" y2="' + H * f + '" stroke="#C0C0FF" stroke-opacity=".2"/>'; }).join('')
        + g.lines.map(function (l, k) {
          var s = data.series[l[0]], pts = [];
          for (var i = 0; i < n; i += step) { var v = Math.max.apply(null, s.slice(i, i + step)); pts.push(x(i).toFixed(1) + ',' + (H - 1 - v / top * (H - 4)).toFixed(1)); }
          return '<polyline fill="none" stroke="' + LINE[k] + '" stroke-width="2" stroke-linejoin="round" vector-effect="non-scaling-stroke" points="' + pts.join(' ') + '"/>';
        }).reverse().join('') + '<line class="ui-cross" y1="0" y2="' + H + '" stroke="#fff" stroke-opacity=".7" vector-effect="non-scaling-stroke" visibility="hidden"/>';
      $('.graph-title>span', fig).textContent = g.title + ' — 0–' + num(top) + ' ' + g.unit;
      $$('.ui-axis span', fig)[0].textContent = n ? new Date(time[0] * 1000).toLocaleTimeString() : '';
      $$('.ui-axis span', fig)[1].textContent = n ? new Date(time[n - 1] * 1000).toLocaleTimeString() : '';
    });
    point();
    var t = $('.ui-gtable', host);
    t.hidden = !asTable.checked;
    if (asTable.checked) {
      var cols = [{ label: T('Time'), v: function (r) { return time[r]; }, t: function (r) { return new Date(time[r] * 1000).toLocaleTimeString(); } }];
      G.forEach(function (g) { g.lines.forEach(function (l) { cols.push({ label: g.title + ': ' + l[1], cls: 'right', v: function (r) { return data.series[l[0]][r]; } }); }); });
      var idx = []; for (var i = n - 1; i >= 0; i--) idx.push(i);
      grid(t, 'graphtable', cols, idx);
    }
  }
  // the key line reads the values under the pointer, else the newest ones
  function point() {
    var time = data.series.timestamp, n = time.length, i = hover >= 0 ? Math.min(hover, n - 1) : n - 1;
    if (i < 0) return;
    G.forEach(function (g, gi) {
      var fig = $('[data-g="' + gi + '"]', host);
      $$('.ui-keys b', fig).forEach(function (b, k) { var v = data.series[g.lines[k][0]][i]; b.textContent = g.unit ? (+v).toFixed(1) : num(v); });
      var c = $('.ui-cross', fig);
      c.setAttribute('visibility', hover >= 0 ? 'visible' : 'hidden');
      c.setAttribute('x1', i * W / Math.max(1, n - 1)); c.setAttribute('x2', i * W / Math.max(1, n - 1));
      var ax = $$('.ui-axis span', fig)[1];
      ax.textContent = new Date(time[hover >= 0 ? i : n - 1] * 1000).toLocaleTimeString();
      ax.classList.toggle('ui-hot', hover >= 0);
    });
  }
  on(host, 'pointermove', 'svg', function (e) {
    if (!data) return;
    var r = this.getBoundingClientRect(), n = data.series.timestamp.length;
    hover = Math.max(0, Math.min(n - 1, Math.round((e.clientX - r.left) / r.width * (n - 1)))); point();
  });
  host.addEventListener('pointerout', function (e) { if (e.target.closest('svg') && data) { hover = -1; point(); } });
  on(host, 'keydown', 'svg', function (e) {
    if (!data || (e.key !== 'ArrowLeft' && e.key !== 'ArrowRight')) return;
    var n = data.series.timestamp.length, d = Math.max(1, Math.round(n / 60));
    hover = Math.max(0, Math.min(n - 1, (hover < 0 ? n - 1 : hover) + (e.key === 'ArrowLeft' ? -d : d)));
    point(); e.preventDefault();
  });
  host.addEventListener('focusout', function () { if (data) { hover = -1; point(); } });
  every(host, 3000, load);
};

// --- preferences: every setting the core publishes, a tab per section ----------------------------

PAGES.options = function () {
  var host = $('#ui-prefs');
  if (!host || !ADMIN) return;
  var SECTION = { identity: T('General'), connection: T('Connection'), networks: T('Networks'), servers: T('Server'), downloads: T('Downloads'), disk: T('Disk'), security: T('Security'), upload: T('Upload'), usenet: 'Usenet', bittorrent: 'BitTorrent', ed3k: 'ed3k', logging: T('Logging'), webserver: T('Web Interface') };
  var changed = {}, values = {}, schema = [], adv = sget('prefsadv') === '1', search = '';
  host.innerHTML = note(T('Loading…'));
  Promise.all([api('preferences.schema'), api('preferences.get')]).then(function (a) {
    schema = Array.isArray(a[0]) ? a[0] : a[0].items || a[0].preferences || [];
    values = a[1].preferences || a[1];
    var simple = $('#prefs-simple'); if (simple) simple.hidden = true;
    host.innerHTML = '<div class="filterbar"><input type="search" placeholder="' + esc(T('Find a setting')) + '" aria-label="' + esc(T('Find a setting')) + '"> <label><input type="checkbox"' + (adv ? ' checked' : '') + '> ' + esc(T('Show advanced settings')) + '</label> <button type="button" class="ui-save" disabled>' + esc(T('Apply')) + '</button> <span class="ui-count"></span></div><div class="ui-sections"></div>';
    var find = $('input[type=search]', host), box = $('.ui-sections', host);
    function shown(p, sec) {
      if (search) return (p.key + ' ' + p.description).toLowerCase().indexOf(search) >= 0;
      return p.section === sec && (adv || !p.advanced);
    }
    function row(p) {
      var v = p.key in changed ? changed[p.key] : values[p.key], id = 'pref-' + p.key, off = p.writable ? '' : ' disabled', c;
      if (p.kind === 'boolean') c = '<input type="checkbox" id="' + id + '" data-key="' + p.key + '"' + (v ? ' checked' : '') + off + '>';
      else if (p.kind === 'integer') c = '<input type="number" id="' + id + '" data-key="' + p.key + '" value="' + esc(v) + '"' + (p.min != null ? ' min="' + p.min + '"' : '') + (p.max != null ? ' max="' + p.max + '"' : '') + ' step="1"' + off + '> ' + esc(p.unit || '');
      else c = '<input type="' + (/password|secret|apikey|token/i.test(p.key) ? 'password' : 'text') + '" id="' + id + '" data-key="' + p.key + '" value="' + esc(Array.isArray(v) ? v.join(' ') : v) + '"' + (p.maxLength ? ' maxlength="' + p.maxLength + '"' : '') + ' autocomplete="off"' + off + '>';
      return '<div class="pref-row ui-pref' + (p.key in changed ? ' ui-changed' : '') + '"><label for="' + id + '">' + esc(p.description) + (p.restartRequired ? ' <i>' + esc(T('(after a restart)')) + '</i>' : '') + '<small>' + esc(p.key) + (p.default !== undefined && p.default !== '' && typeof p.default !== 'object' ? ' · ' + esc(emqFmt(T('default: %1'), String(p.default))) : '') + '</small></label><span>' + c + '</span></div>';
    }
    function pane(sec) { return function (p) {
      var rowsNow = schema.filter(function (x) { return shown(x, sec); });
      p.innerHTML = (sec === 'security' && !search ? '<div class="ui-inline"><button type="button" data-run="ipfilter.reload">' + esc(T('Reload IP filter')) + '</button> <button type="button" data-run="ipfilter.update">' + esc(T('Update IP filter now')) + '</button> <button type="button" data-run="geoip.update">' + esc(T('Update country database now')) + '</button></div>' : '')
        + (sec === 'connection' && !search ? '<div class="ui-inline"><button type="button" data-run="nat.refresh">' + esc(T('Renew port mappings')) + '</button></div>' : '')
        + (rowsNow.map(row).join('') || note(T('Nothing to show.')));
      p.addEventListener('input', function (e) {
        var x = e.target, k = x.dataset.key; if (!k) return;
        var s = schema.find(function (q) { return q.key === k; });
        var v = s.kind === 'boolean' ? x.checked : s.kind === 'integer' ? (x.value === '' ? NaN : +x.value) : x.value;
        var was = Array.isArray(values[k]) ? values[k].join(' ') : values[k];
        if (v === was) delete changed[k]; else changed[k] = v;
        x.closest('.ui-pref').classList.toggle('ui-changed', k in changed);
        count();
      });
      on(p, 'click', '[data-run]', function () {
        var b = this; b.disabled = true;
        run(b.dataset.run, {}, function (j) { return j.entries != null ? emqFmt(T('%1 ranges loaded.'), num(j.entries)) : j.message || T('Done.'); }).then(function () { b.disabled = false; });
      });
    }; }
    function count() {
      var n = Object.keys(changed).length;
      $('.ui-save', host).disabled = !n;
      $('.ui-count', host).textContent = n ? emqFmt(T('%1 changed'), n) : '';
    }
    function build() {
      if (search) { box.innerHTML = '<div class="ui-pane"></div>'; pane('')($('.ui-pane', box)); return; }
      var have = Object.keys(SECTION).filter(function (k) { return schema.some(function (p) { return shown(p, k); }); });
      tabs(box, 'prefs', have.map(function (k) { return { id: k, label: SECTION[k], draw: pane(k) }; }));
    }
    find.oninput = function () { search = find.value.trim().toLowerCase(); build(); };
    $('input[type=checkbox]', host).onchange = function () { adv = this.checked; sset('prefsadv', adv ? '1' : '0'); build(); };
    $('.ui-save', host).onclick = function () {
      var bad = Object.keys(changed).find(function (k) { return typeof changed[k] === 'number' && isNaN(changed[k]); });
      if (bad) { toast(emqFmt(T('%1 needs a number.'), bad), true); return; }
      var late = schema.some(function (p) { return p.restartRequired && p.key in changed; });
      api('preferences.patch', changed).then(function (j) {
        schema.forEach(function (p) { if (p.key in j) values[p.key] = j[p.key]; });
        changed = {}; count(); build();
        toast(late ? T('Saved. Some settings are used after a restart.') : T('Saved.'));
        if (j.downloadLimit && j.downloadLimit.hint) toast(j.downloadLimit.hint);
      }, function (e) { toast(e.message, true); });
    };
    window.addEventListener('beforeunload', function (e) { if (Object.keys(changed).length) e.preventDefault(); });
    build();
  }, function (e) { host.innerHTML = note(e.message); });
};

document.addEventListener('DOMContentLoaded', function () {
  $$('table[data-filter]').forEach(arrange);
  treeFetch();   // what was open in this tab
  var p = PAGES[curPage()];
  if (p) p();
  push();
});

return { rows: rows, arrange: arrange, api: api, openRows: openRows };
})();
