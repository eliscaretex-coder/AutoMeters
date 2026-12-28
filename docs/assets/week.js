// "Week close": one Monday-to-Sunday week (Irish time), every meter input on
// its own row, with the usage in litres and m³ and the counter (7111) at the
// start and the end of the week. Made to be copied into a spreadsheet:
// "Copy table" copies everything, a click on a column title copies that
// column, a click on a value copies the value.
// "Download CSV" saves the same week day by day (start, end and usage per day).
//
// Start of a day = last reading before its midnight; end = last reading up to
// the next midnight. Usage counts only real usage (count adjustments are left
// out, as in the rest of the page), so end − start can differ after an adjustment.
import { TIME_ZONE } from './config.js';
import * as api from './api.js';
import { loadSheet, clearSheet, initSheet } from './sheet.js';

const WEEKS_OFFERED = 12;
const $ = (id) => document.getElementById(id);

export const KIND_ORDER = ['washer', 'boiler', 'canteen', 'other'];
export const KIND_LABEL = { washer: 'Washing machines', boiler: 'Boiler', canteen: 'Canteen', other: 'Other meters' };
const CH_ORDER = ['Cold', 'Warm', 'Hot'];
export const chRank = (c) => { const i = CH_ORDER.indexOf(c); return i < 0 ? 99 : i; };
const KNOWN = { Cold: '--cold', Warm: '--warm', Hot: '--hot' };
export const swatch = (name) => `<span class="swatch" style="background:var(${KNOWN[name] || '--water'})"></span>`;
export const esc = (s) => String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

// Calendar days as 'YYYY-MM-DD' keys (Irish dates)
export const dayKey = (d) => new Intl.DateTimeFormat('en-CA', { timeZone: TIME_ZONE }).format(d);
const keyDate = (key) => new Date(`${key}T12:00:00Z`);
export const addDays = (key, n) => { const d = keyDate(key); d.setUTCDate(d.getUTCDate() + n); return d.toISOString().slice(0, 10); };
const mondayOf = (key) => addDays(key, -((keyDate(key).getUTCDay() + 6) % 7));
const thisMonday = () => mondayOf(dayKey(new Date()));
export const hmFmt = new Intl.DateTimeFormat('en-GB', { timeZone: TIME_ZONE, hour: '2-digit', minute: '2-digit', hourCycle: 'h23' });
// The UTC instant of Irish midnight at the start of a day (00:00 or 23:00 UTC the day before)
export function dayStart(key) {
  for (const iso of [`${addDays(key, -1)}T23:00:00Z`, `${key}T00:00:00Z`]) {
    const d = new Date(iso);
    if (dayKey(d) === key && hmFmt.format(d) === '00:00') return d;
  }
  return new Date(`${key}T00:00:00Z`);
}
const fmtShort = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'short', day: 'numeric', month: 'short', year: 'numeric', timeZone: 'UTC' }).format(keyDate(key));
export const fmtNoYear = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'short', day: 'numeric', month: 'short', timeZone: 'UTC' }).format(keyDate(key));
const weekdayName = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'long', timeZone: 'UTC' }).format(keyDate(key));

// ---------------------------------------------------------------------------
// The numbers for one week
// ---------------------------------------------------------------------------
// Returns { monday, days, closed, inputs: [{ device, channel, days: [7 × {start, end, usedL, usedP} | null], week }] }
// start / end are readings ({ litres, pulses, created_at }) or null.
export async function computeWeek(monday) {
  const days = Array.from({ length: 7 }, (_, i) => addDays(monday, i));
  const bounds = [...days, addDays(monday, 7)].map((k) => dayStart(k).toISOString());
  const nowIso = new Date().toISOString();

  const devices = await api.listDevices();
  const ids = devices.map((d) => d.id);
  const [totals, rows] = await Promise.all([
    api.latestTotals(ids),
    api.readingsBetween({ ids, since: bounds[0], until: bounds[7] }),
  ]);

  // Every meter input known (from the latest totals and from the week itself)
  const inputs = new Map();
  for (const r of [...totals, ...rows]) inputs.set(`${r.device_id}|${r.channel}`, { deviceId: r.device_id, channel: r.channel });
  const byInput = new Map([...inputs.keys()].map((k) => [k, []]));
  for (const r of rows) byInput.get(`${r.device_id}|${r.channel}`).push(r);

  // Value just before Monday 00:00 for every input (one small request each)
  const before = new Map(await Promise.all([...inputs.entries()].map(async ([k, x]) =>
    [k, await api.lastReadingBefore({ deviceId: x.deviceId, channel: x.channel, before: bounds[0] })])));

  const devById = new Map(devices.map((d) => [d.id, d]));
  const order = [...inputs.entries()].filter(([, x]) => devById.has(x.deviceId)).sort(([, a], [, b]) => {
    const da = devById.get(a.deviceId); const db = devById.get(b.deviceId);
    return KIND_ORDER.indexOf(da.kind) - KIND_ORDER.indexOf(db.kind) || (da.sort_order ?? 100) - (db.sort_order ?? 100) ||
      da.name.localeCompare(db.name) || chRank(a.channel) - chRank(b.channel) || a.channel.localeCompare(b.channel);
  });

  const out = [];
  for (const [k, x] of order) {
    const list = byInput.get(k);
    let last = before.get(k);  // latest reading so far
    let weekStart = last;
    let weekUsedL = 0; let weekUsedP = 0; let any = false;
    const perDay = [];
    let i = 0;
    for (let n = 0; n < 7; n++) {
      if (bounds[n] > nowIso) { perDay.push(null); continue; }  // future days of this week: nothing to say yet
      const start = last;
      let usedL = 0; let usedP = 0; let seen = false; let first = null;
      for (; i < list.length && list[i].created_at < bounds[n + 1]; i++) {
        const r = list[i];
        if (r.used_l != null) {
          usedL += Number(r.used_l) || 0;
          if (last?.pulses != null && r.pulses != null) usedP += Math.max(0, Number(r.pulses) - Number(last.pulses));
        }
        last = r; seen = true; first ??= r;
        if (!weekStart) weekStart = r;  // meter installed during the week
      }
      // A meter that had no reading yet on this day: nothing to say
      if (!start && !seen) { perDay.push(null); continue; }
      perDay.push({ start: start || first, end: last, usedL, usedP });
      weekUsedL += usedL; weekUsedP += usedP; any = true;
    }
    out.push({
      device: devById.get(x.deviceId),
      channel: x.channel,
      days: perDay,
      week: any ? { start: weekStart, end: last, usedL: weekUsedL, usedP: weekUsedP } : null,
    });
  }
  return { monday, days, closed: bounds[7] <= nowIso, inputs: out };
}

// ---------------------------------------------------------------------------
// CSV: every day and the whole week, start / end / usage in L, m³ and counter
// ---------------------------------------------------------------------------
// Numbers without thousands separators: Excel reads them as numbers.
export const num = (v, dp) => (v == null || Number.isNaN(Number(v)) ? '' : String(Number(Number(v).toFixed(dp))));
const cell = (v) => (v == null ? '' : /[",\n]/.test(String(v)) ? `"${String(v).replace(/"/g, '""')}"` : String(v));

export function weekCsv(w) {
  const header = ['meter', 'kind', 'channel', 'period', 'date', 'day',
    'start_l', 'end_l', 'used_l', 'start_m3', 'end_m3', 'used_m3', 'start_counter', 'end_counter', 'used_counter'];
  const out = [header.join(',')];
  const line = (d, ch, period, date, day, v) => out.push([
    d.name, d.kind, ch, period, date, day,
    num(v?.start?.litres, 3), num(v?.end?.litres, 3), num(v?.usedL, 3),
    num(v?.start?.litres != null ? v.start.litres / 1000 : null, 6), num(v?.end?.litres != null ? v.end.litres / 1000 : null, 6),
    num(v?.usedL != null ? v.usedL / 1000 : null, 6),
    num(v?.start?.pulses, 0), num(v?.end?.pulses, 0), num(v?.usedP, 0),
  ].map(cell).join(','));
  const nowIso = new Date().toISOString();
  for (const x of w.inputs) {
    w.days.forEach((day, n) => {
      if (dayStart(day).toISOString() > nowIso) return;  // future days: no row
      line(x.device, x.channel, 'day', day, weekdayName(day), x.days[n]);
    });
    line(x.device, x.channel, 'week', `${w.days[0]} to ${w.days[6]}`, 'Monday to Sunday', x.week);
  }
  return out.join('\r\n');
}

// ---------------------------------------------------------------------------
// The "Week close" section
// ---------------------------------------------------------------------------
const cache = new Map();  // monday -> computed week (closed weeks only: they do not change)
let current = null;       // the week on screen
let loading = 0;

const DEC_KEY = 'autometers.decimal';
export const decimalMark = () => (localStorage.getItem(DEC_KEY) === ',' ? ',' : '.');

export const nfL = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 0 });
export const nfM3 = new Intl.NumberFormat('en-IE', { minimumFractionDigits: 3, maximumFractionDigits: 3 });
const nfInt = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 0, useGrouping: false });

// The columns of the table: title, value for the copy (plain number), value on screen.
const COLUMNS = [
  { title: 'Meter', copy: (x) => x.device.name, show: (x) => esc(x.device.name) },
  { title: 'Inlet', copy: (x) => x.channel, show: (x) => `<span class="inlet">${swatch(x.channel)}${esc(x.channel)}</span>` },
  { title: 'Used (L)', num: true, copy: (x) => x.week && num(x.week.usedL, 1), show: (x) => x.week ? nfL.format(x.week.usedL) : '–' },
  { title: 'Used (m³)', num: true, copy: (x) => x.week && num(x.week.usedL / 1000, 3), show: (x) => x.week ? nfM3.format(x.week.usedL / 1000) : '–' },
  { title: 'Counter start', num: true, counter: true, tip: 'The 7111 counter at Monday 00:00', copy: (x) => x.week?.start?.pulses ?? '', show: (x) => x.week?.start?.pulses != null ? nfInt.format(x.week.start.pulses) : '–' },
  { title: 'Counter end', num: true, counter: true, tip: 'The 7111 counter at Sunday 24:00 (or now, for this week)', copy: (x) => x.week?.end?.pulses ?? '', show: (x) => x.week?.end?.pulses != null ? nfInt.format(x.week.end.pulses) : '–' },
  { title: 'Counter used', num: true, counter: true, tip: 'Pulses counted during the week', copy: (x) => x.week && num(x.week.usedP, 0), show: (x) => x.week ? nfInt.format(x.week.usedP) : '–' },
];
const copyValue = (col, x) => {
  const v = col.copy(x);
  if (v == null || v === false) return '';
  return col.num ? String(v).replace('.', decimalMark()) : String(v);
};

function fillWeeks() {
  const sel = $('wk-week');
  const mon = thisMonday();
  const opts = [];
  for (let i = 0; i < WEEKS_OFFERED; i++) {
    const from = addDays(mon, -7 * i);
    opts.push(`<option value="${from}">${fmtShort(from)} – ${fmtShort(addDays(from, 6))}${i === 0 ? ' (this week, not closed yet)' : ''}</option>`);
  }
  const keep = sel.value;
  sel.innerHTML = opts.join('');
  // Default: last week, the most recent closed one
  sel.value = keep && [...sel.options].some((o) => o.value === keep) ? keep : addDays(mon, -7);
}

function render(w) {
  current = w;
  const status = $('wk-status');
  status.textContent = w.closed ? 'Closed' : 'Not closed yet: values so far';
  status.className = `wk-status${w.closed ? ' closed' : ''}`;
  if (!w.inputs.length) {
    $('wk-table').innerHTML = '<p class="empty">No meters yet.</p>';
    $('wk-totals').innerHTML = '';
    return;
  }
  let prevKind = null;
  const body = w.inputs.map((x, i) => {
    const newGroup = x.device.kind !== prevKind && i > 0;
    prevKind = x.device.kind;
    return `<tr${newGroup ? ' class="group-start"' : ''}>${COLUMNS.map((c, ci) => {
      const v = copyValue(c, x);
      return `<td class="${[c.num && 'num', c.counter && 'counter', v !== '' && 'copyable'].filter(Boolean).join(' ')}"${v !== '' ? ` data-r="${i}" data-c="${ci}" title="Click to copy"` : ''}>${c.show(x)}</td>`;
    }).join('')}</tr>`;
  }).join('');
  $('wk-table').innerHTML = `<table class="wk">
    <thead><tr>${COLUMNS.map((c, ci) => `<th class="${c.num ? 'num ' : ''}copyable" data-col="${ci}" title="${c.tip ? `${c.tip}. ` : ''}Click to copy this column">${c.title}</th>`).join('')}</tr></thead>
    <tbody>${body}</tbody>
  </table>`;

  // Totals per kind and inlet, under the table (not part of the copy)
  const groups = KIND_ORDER.map((k) => [k, w.inputs.filter((x) => x.device.kind === k && x.week)]).filter(([, l]) => l.length);
  $('wk-totals').innerHTML = groups.map(([k, list]) => {
    const byCh = new Map();
    for (const x of list) byCh.set(x.channel, (byCh.get(x.channel) || 0) + x.week.usedL);
    const sum = [...byCh.values()].reduce((a, b) => a + b, 0);
    const parts = byCh.size > 1 ? ` <span class="muted">(${[...byCh.entries()].sort(([a], [b]) => chRank(a) - chRank(b))
      .map(([c, v]) => `${swatch(c)} ${nfL.format(v)}`).join(' · ')})</span>` : '';
    return `<div><b>${KIND_LABEL[k] || k}</b>: ${nfL.format(sum)} L = ${nfM3.format(sum / 1000)} m³${parts}</div>`;
  }).join('');
}

// Two views of the same week: the spreadsheet column (default) or the usage table.
const view = () => ($('wk-usage').hidden ? 'sheet' : 'usage');
function setView(v) {
  $('wk-sheet').hidden = v !== 'sheet';
  $('wk-usage').hidden = v !== 'usage';
  document.querySelectorAll('[data-wk-view]').forEach((b) => b.setAttribute('aria-pressed', String(b.dataset.wkView === v)));
}

const isOpen = () => $('week-close') && !$('week-close').hidden;

// Opens / closes the section (hidden until the "Week close" button is clicked).
function toggle(open) {
  $('week-close').hidden = !open;
  $('wk-open').setAttribute('aria-expanded', String(open));
  $('wk-open').classList.toggle('active', open);
  if (open) loadWeek();
}

export async function loadWeek({ force = false } = {}) {
  if (!isOpen()) { if (force) cache.clear(); return; }  // loaded only while open
  fillWeeks();
  const monday = $('wk-week').value;
  if (view() === 'sheet') { if (force) cache.clear(); loadSheet(monday, { force }); return; }
  const job = ++loading;
  $('wk-range').textContent = `${fmtNoYear(monday)} 00:00 to ${fmtNoYear(addDays(monday, 6))} 24:00`;
  try {
    let w = !force && cache.get(monday);
    if (!w) {
      if (current?.monday !== monday) $('wk-table').innerHTML = '<p class="empty">Loading…</p>';
      w = await computeWeek(monday);
      if (w.closed) cache.set(monday, w);
    }
    if (job !== loading) return;  // another week was picked meanwhile
    render(w);
    $('wk-msg').textContent = '';
  } catch (err) {
    console.error(err);
    if (job !== loading) return;
    $('wk-table').innerHTML = `<p class="empty">Could not load this week (${esc(err.message)}).</p>`;
  }
}

// Open a week in the section (from the weekly table) and scroll to it.
export function showWeek(monday) {
  fillWeeks();
  if (![...$('wk-week').options].some((o) => o.value === monday)) return;
  $('wk-week').value = monday;
  setView('usage');
  toggle(true);
  $('week-close').scrollIntoView({ behavior: 'smooth', block: 'start' });
}

export function clearWeek() {
  cache.clear();
  clearSheet();
  if ($('week-close')) toggle(false);
  current = null;
  if ($('wk-table')) { $('wk-table').innerHTML = ''; $('wk-totals').innerHTML = ''; }
}

// ---------------------------------------------------------------------------
// Copying
// ---------------------------------------------------------------------------
export async function copyText(text, what, msg = $('wk-msg')) {
  try {
    await navigator.clipboard.writeText(text);
  } catch {
    // Older browsers / no permission: copy through a hidden text box
    const t = document.createElement('textarea');
    t.value = text;
    t.style.position = 'fixed'; t.style.opacity = '0';
    document.body.appendChild(t);
    t.select();
    document.execCommand('copy');
    t.remove();
  }
  msg.textContent = `Copied ${what}.`;
  clearTimeout(copyText.timer);
  copyText.timer = setTimeout(() => { msg.textContent = ''; }, 2500);
}
const flash = (el) => { el.classList.remove('flash'); void el.offsetWidth; el.classList.add('flash'); };

function onTableClick(e) {
  if (!current) return;
  const td = e.target.closest('td.copyable');
  if (td) {
    const x = current.inputs[Number(td.dataset.r)];
    const col = COLUMNS[Number(td.dataset.c)];
    const v = copyValue(col, x);
    flash(td);
    copyText(v, `${v} (${x.device.name} ${x.channel}, ${col.title.toLowerCase()})`);
    return;
  }
  const th = e.target.closest('th.copyable');
  if (th) {
    const col = COLUMNS[Number(th.dataset.col)];
    flash(th);
    copyText(current.inputs.map((x) => copyValue(col, x)).join('\n'), `the column "${col.title}" (${current.inputs.length} rows)`);
  }
}

function copyTable() {
  if (!current) return;
  const lines = [COLUMNS.map((c) => c.title).join('\t'), ...current.inputs.map((x) => COLUMNS.map((c) => copyValue(c, x)).join('\t'))];
  copyText(lines.join('\n'), `the table (${current.inputs.length} rows): paste it into the spreadsheet`);
}

async function downloadCsv() {
  const btn = $('wk-csv');
  const monday = $('wk-week').value;
  btn.disabled = true;
  try {
    const w = current?.monday === monday ? current : await computeWeek(monday);
    const a = document.createElement('a');
    // BOM so Excel opens the file as UTF-8 (m³)
    a.href = URL.createObjectURL(new Blob(['﻿', weekCsv(w)], { type: 'text/csv;charset=utf-8' }));
    a.download = `water-week-${monday}.csv`;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  } catch (err) {
    console.error(err);
    $('wk-msg').textContent = `Download failed (${err.message}).`;
  } finally {
    btn.disabled = false;
  }
}

if ($('wk-week')) {
  fillWeeks();
  $('wk-week').addEventListener('focus', fillWeeks);  // the page can stay open across a Monday
  $('wk-week').addEventListener('change', () => loadWeek());
  $('wk-open').addEventListener('click', () => toggle($('week-close').hidden));
  $('wk-close').addEventListener('click', () => { toggle(false); $('wk-open').focus(); });
  document.querySelectorAll('[data-wk-view]').forEach((b) => b.addEventListener('click', () => { setView(b.dataset.wkView); loadWeek(); }));
  initSheet(() => loadWeek());
  $('wk-copy').addEventListener('click', copyTable);
  $('wk-csv').addEventListener('click', downloadCsv);
  $('wk-table').addEventListener('click', onTableClick);
  const dec = $('wk-decimal');
  dec.value = decimalMark();
  dec.addEventListener('change', () => { localStorage.setItem(DEC_KEY, dec.value); });
}
