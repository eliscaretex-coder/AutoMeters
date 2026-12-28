// "Week close" > "Spreadsheet": the counter of every meter on Monday morning
// (07:00 unless changed), in the same row order and units as the weekly
// spreadsheet, so one click copies the whole column.
//
// Where a value comes from, in this order:
//  1. the reader, when it was heard close to that time;
//  2. the value typed on the page (Mains, meters without a reader yet);
//  3. the reader's last value, when it was silent at that time (marked).
//
// Under it: Mains compared with Boiler + Canteen, week by week.
import { OFFLINE_AFTER_MIN } from './config.js';
import * as api from './api.js';
import { esc, addDays, dayStart, fmtNoYear, nfM3, copyText } from './week.js';

const $ = (id) => document.getElementById(id);
const COMPARE_WEEKS = 8;
const ALERT_PCT = 10;  // difference between Mains and Boiler + Canteen worth a look

// The rows of the spreadsheet, top to bottom. factor = litres per count.
const washer = (n, warm, hot) => [['Warm', warm], ['Hot', hot], ['Cold', 10]]
  .map(([channel, factor]) => ({ key: `washer${n}-${channel.toLowerCase()}`, label: `Washer ${n} ${channel}`, factor, washer: n, channel }));
export const ROWS = [
  { key: 'mains', label: 'Mains Council Water Meter', factor: 1000, name: /mains|council/i },
  { key: 'canteen', label: 'Canteen Water Meter', factor: 10, kind: 'canteen', name: /canteen/i },
  { key: 'chemical', label: 'Chemical Room Water Meter', factor: 10, name: /chemical/i },
  { key: 'boiler', label: 'Boiler Water Meter', factor: 10, kind: 'boiler', name: /boiler/i },
  ...washer(9, 1, 1), ...washer(8, 10, 10),
  ...[1, 2, 3, 4, 5, 6, 7].flatMap((n) => washer(n, 1, 1)),
];
const rowOf = (key) => ROWS.find((r) => r.key === key);

// ---------------------------------------------------------------------------
// Time of the reading
// ---------------------------------------------------------------------------
const TIME_KEY = 'autometers.sheetTime';
const readTime = () => { const t = localStorage.getItem(TIME_KEY); return /^\d\d:\d\d$/.test(t || '') ? t : '07:00'; };
// The clocks change on Sundays, so on a Monday the hours count straight from midnight.
function instantOf(monday, time) {
  const [h, m] = time.split(':').map(Number);
  return new Date(dayStart(monday).getTime() + (h * 60 + m) * 60000);
}
const whenFmt = new Intl.DateTimeFormat('en-IE', { timeZone: 'Europe/Dublin', weekday: 'short', day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit', hourCycle: 'h23' });
function isoWeek(monday) {
  const thu = new Date(`${addDays(monday, 3)}T12:00:00Z`);
  return 1 + Math.floor((thu - new Date(Date.UTC(thu.getUTCFullYear(), 0, 1))) / (7 * 86400000));
}

// ---------------------------------------------------------------------------
// Typed values: Supabase, or this browser until the SQL file is run
// ---------------------------------------------------------------------------
const LOCAL_KEY = 'autometers.sheetValues';
const localAll = () => { try { return JSON.parse(localStorage.getItem(LOCAL_KEY)) || {}; } catch { return {}; } };
let localOnly = false;

async function loadTyped(from, to) {
  const local = localAll();
  let rows;
  try {
    rows = await api.sheetValues({ from, to });
    localOnly = false;
  } catch (err) {
    if (err.status !== 404) throw err;
    localOnly = true;  // table not created yet
    return new Map(Object.entries(local));
  }
  const typed = new Map(rows.map((r) => [`${r.monday}|${r.row_key}`, Number(r.value)]));
  // Values typed before the table existed: move them there once
  for (const [k, value] of Object.entries(local)) {
    const [monday, key] = k.split('|');
    if (monday < from || monday > to) continue;
    if (!typed.has(k)) { await api.saveSheetValue({ monday, key, value }); typed.set(k, value); }
    delete local[k];
    localStorage.setItem(LOCAL_KEY, JSON.stringify(local));
  }
  return typed;
}

async function saveTyped(monday, key, value) {
  if (localOnly) {
    const all = localAll();
    if (value == null) delete all[`${monday}|${key}`]; else all[`${monday}|${key}`] = value;
    localStorage.setItem(LOCAL_KEY, JSON.stringify(all));
  } else if (value == null) await api.deleteSheetValue({ monday, key });
  else await api.saveSheetValue({ monday, key, value });
}

// "118511", "118 511", "118,511" and "118.511" are all 118511; "118511,4" is 118511.4
export function parseCount(text) {
  let t = text.replace(/\s/g, '');
  if (!t) return null;
  if (/^\d{1,3}([.,]\d{3})+$/.test(t)) t = t.replace(/[.,]/g, '');
  t = t.replace(',', '.');
  return /^\d{1,11}(\.\d{1,3})?$/.test(t) ? Number(t) : NaN;
}

// ---------------------------------------------------------------------------
// Which reader input belongs to which row
// ---------------------------------------------------------------------------
export function matchInputs(devices, totals) {
  const newest = [...devices].sort((a, b) => String(b.last_seen || '').localeCompare(String(a.last_seen || '')));
  const out = new Map();
  for (const row of ROWS) {
    const dev = newest.find((d) => {
      if (row.washer) return d.kind === 'washer' && Number(d.name.match(/\d+/)?.[0]) === row.washer;
      return d.kind === row.kind || row.name.test(d.name);
    });
    if (!dev) continue;
    const mine = totals.filter((t) => t.device_id === dev.id);
    // Single meters use one input of the reader: the one that has counted most
    const input = row.channel
      ? mine.find((t) => t.channel.toLowerCase() === row.channel.toLowerCase())
      : mine.sort((a, b) => Number(b.pulses) - Number(a.pulses))[0];
    if (input) out.set(row.key, { deviceId: dev.id, channel: input.channel });
  }
  return out;
}

// ---------------------------------------------------------------------------
// The numbers
// ---------------------------------------------------------------------------
const cache = new Map();  // reader values at times that are well in the past

async function readerAt(input, instant) {
  const k = `${input.deviceId}|${input.channel}|${instant.toISOString()}`;
  if (cache.has(k)) return cache.get(k);
  const until = new Date(Math.min(instant.getTime() + 1, Date.now()));
  const r = await api.readingAt({ ...input, before: until.toISOString() });
  let v = null;
  if (r?.pulses != null) {
    // A reading covers the time until its last repeat (last_at)
    const heard = Math.min(new Date(r.reading?.last_at || r.created_at).getTime(), until.getTime());
    v = {
      value: Number(r.pulses), heard: new Date(heard),
      stale: until.getTime() - heard > OFFLINE_AFTER_MIN * 60000,
      lpp: Number(r.pulses) > 0 && r.litres != null ? Number(r.litres) / Number(r.pulses) : null,
    };
  }
  if (Date.now() - instant.getTime() > 86400000) cache.set(k, v);
  return v;
}

function pick(auto, typed) {
  if (auto && !auto.stale) return { ...auto, from: 'reader' };
  const silent = auto ? { ...auto, from: 'stale' } : null;
  if (typed != null) return { value: typed, from: 'typed', silent };
  return silent || { value: null, from: 'none' };
}

const usedM3 = (row, start, end) => (start?.value == null || end?.value == null ? null : (end.value - start.value) * row.factor / 1000);

async function compute(monday, time) {
  const closing = addDays(monday, 7);  // the Monday of the reading
  const mondays = Array.from({ length: COMPARE_WEEKS + 1 }, (_, i) => addDays(closing, -7 * i));
  const devices = await api.listDevices();
  const [totals, typed] = await Promise.all([
    api.latestTotals(devices.map((d) => d.id)),
    loadTyped(mondays[COMPARE_WEEKS], closing),
  ]);
  const inputs = matchInputs(devices, totals);
  const cells = new Map();
  const fill = async (key, m) => {
    const input = inputs.get(key);
    const auto = input ? await readerAt(input, instantOf(m, time)) : null;
    cells.set(`${m}|${key}`, pick(auto, typed.get(`${m}|${key}`)));
  };
  const jobs = [];
  for (const r of ROWS) for (const m of mondays.slice(0, 2)) jobs.push(fill(r.key, m));
  for (const key of ['mains', 'boiler', 'canteen']) for (const m of mondays.slice(2)) jobs.push(fill(key, m));
  await Promise.all(jobs);
  return { closing, mondays, time, cells };
}

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
let current = null;
let job = 0;
const at = (m, key) => current.cells.get(`${m}|${key}`);

function cellHtml(row, m) {
  const c = at(m, row.key);
  if (c.from === 'reader') return `<td class="num counter copyable" data-copy="${c.value}" title="Click to copy">${c.value}</td>`;
  return `<td class="num"><input class="sh-in counter" inputmode="decimal" autocomplete="off" data-m="${m}" data-key="${row.key}"
    value="${c.from === 'typed' ? c.value : ''}" placeholder="${c.from === 'stale' ? c.value : ''}" aria-label="${esc(row.label)}, ${fmtNoYear(m)}"></td>`;
}

function noteOf(row) {
  const [m, prev] = current.mondays;
  const c = at(m, row.key);
  const used = usedM3(row, at(prev, row.key), c);
  const notes = [];
  if (c.from === 'stale') notes.push(`<span class="sh-warn">Reader silent since ${whenFmt.format(c.heard)}</span>`);
  if (used < 0) notes.push('<span class="sh-warn">Lower than the Monday before: check it</span>');
  if (c.lpp && Math.abs(c.lpp / row.factor - 1) > 0.01) {
    notes.push(`<span class="sh-warn">Reader set to ${Number(c.lpp.toFixed(3))} L per count, the spreadsheet uses ${row.factor}</span>`);
  }
  if (notes.length) return notes.join('<br>');
  return { reader: 'Reader', typed: 'Typed', none: '<span class="muted">No reader: type the counter</span>' }[c.from];
}

function render() {
  const [m, prev] = current.mondays;
  const instant = instantOf(m, current.time);
  const early = instant > new Date();
  $('sh-range').textContent = early
    ? `The reading of ${fmtNoYear(m)} ${current.time} has not happened yet: values so far`
    : `Week ${isoWeek(addDays(m, -7))}: counters on ${fmtNoYear(m)} at ${current.time}`;
  $('sh-local').hidden = !localOnly;
  $('sh-table').innerHTML = `<table class="wk">
    <thead><tr><th>Meter</th><th class="num">${fmtNoYear(prev)}</th><th class="num">${fmtNoYear(m)}</th><th class="num">Used (m³)</th><th>From</th></tr></thead>
    <tbody>${ROWS.map((r) => {
      const used = usedM3(r, at(prev, r.key), at(m, r.key));
      return `<tr${r.washer && r.channel === 'Warm' ? ' class="group-start"' : ''}><td>${esc(r.label)}${r.key === 'mains' ? ' <span class="muted">(m³)</span>' : ''}</td>${cellHtml(r, prev)}${cellHtml(r, m)}
        <td class="num">${used == null ? '–' : nfM3.format(used)}</td><td class="sh-note">${noteOf(r)}</td></tr>`;
    }).join('')}</tbody></table>`;
  renderCompare();
}

function renderCompare() {
  const nf = new Intl.NumberFormat('en-IE', { minimumFractionDigits: 1, maximumFractionDigits: 1 });
  const show = (v) => (v == null ? '–' : nf.format(v));
  const sum = { mains: 0, boiler: 0, canteen: 0, n: 0 };
  const line = (label, mains, boiler, canteen, cls = '') => {
    const both = boiler == null || canteen == null ? null : boiler + canteen;
    const diff = mains == null || both == null ? null : mains - both;
    const pct = diff == null || !mains ? null : diff / mains * 100;
    const far = pct != null && Math.abs(pct) > ALERT_PCT;
    return `<tr class="${cls}"><td>${label}</td>${[mains, boiler, canteen, both].map((v) => `<td class="num">${show(v)}</td>`).join('')}
      <td class="num${far ? ' sh-warn' : ''}">${diff == null ? '–' : `${show(diff)}${pct == null ? '' : ` (${pct.toFixed(0)}%)`}`}</td></tr>`;
  };
  const lines = [];
  for (let i = 0; i < COMPARE_WEEKS; i++) {
    const [end, start] = [current.mondays[i], current.mondays[i + 1]];
    const v = Object.fromEntries(['mains', 'boiler', 'canteen'].map((k) => [k, usedM3(rowOf(k), at(start, k), at(end, k))]));
    if (Object.values(v).every((x) => x == null)) continue;
    if (Object.values(v).every((x) => x != null)) {
      for (const k of Object.keys(v)) sum[k] += v[k];
      sum.n++;
    }
    lines.push(line(`Week ${isoWeek(start)} <span class="muted">to ${fmtNoYear(end)}</span>`, v.mains, v.boiler, v.canteen));
  }
  if (sum.n > 1) lines.push(line(`${sum.n} complete weeks`, sum.mains, sum.boiler, sum.canteen, 'sh-total'));
  $('sh-compare').innerHTML = lines.length ? `<table>
    <thead><tr><th>Week</th><th class="num">Mains</th><th class="num">Boiler</th><th class="num">Canteen</th><th class="num">Boiler + Canteen</th><th class="num">Difference</th></tr></thead>
    <tbody>${lines.join('')}</tbody></table>` : '<p class="empty">Type the Mains counter of two Mondays to see the comparison.</p>';
}

const typing = () => document.activeElement?.classList.contains('sh-in');

export async function loadSheet(monday, { force = false } = {}) {
  if (force) cache.clear();
  if (typing() && current?.mondays[0] === addDays(monday, 7)) return;  // the automatic refresh must not clear a value being typed
  const time = readTime();
  const mine = ++job;
  $('sh-time').value = time;
  if (current?.closing !== addDays(monday, 7)) {
    current = null;
    $('sh-range').textContent = '';
    $('sh-table').innerHTML = '<p class="empty">Loading…</p>';
    $('sh-compare').innerHTML = '';
  }
  try {
    const data = await compute(monday, time);
    if (mine !== job || (typing() && current)) return;
    current = data;
    render();
  } catch (err) {
    console.error(err);
    if (mine !== job) return;
    current = null;
    $('sh-table').innerHTML = `<p class="empty">Could not load this week (${esc(err.message)}).</p>`;
  }
}

export function clearSheet() {
  job++;
  cache.clear();
  current = null;
  $('sh-table').innerHTML = '';
  $('sh-compare').innerHTML = '';
}

// ---------------------------------------------------------------------------
// Typing and copying
// ---------------------------------------------------------------------------
async function onTyped(input) {
  const { m, key } = input.dataset;
  const value = parseCount(input.value);
  input.classList.toggle('bad', Number.isNaN(value));
  if (Number.isNaN(value)) { $('sh-msg').textContent = 'Not saved: type only the number on the counter.'; return; }
  const data = current;
  input.disabled = true;
  try {
    await saveTyped(m, key, value);
    $('sh-msg').textContent = value == null ? 'Value removed.' : 'Saved.';
    if (data !== current) return;
    const old = at(m, key);
    // An emptied box goes back to the silent reader's value, if there was one
    data.cells.set(`${m}|${key}`, pick(old.from === 'stale' ? old : old.silent, value));
    const next = document.activeElement?.classList.contains('sh-in') ? document.activeElement.dataset : null;
    render();
    if (next) $('sh-table').querySelector(`[data-m="${next.m}"][data-key="${next.key}"]`)?.focus();
  } catch (err) {
    console.error(err);
    input.disabled = false;
    input.classList.add('bad');
    $('sh-msg').textContent = `Not saved (${err.message}).`;
  }
}

function copyColumn() {
  if (!current) return;
  const values = ROWS.map((r) => at(current.mondays[0], r.key).value);
  const blank = values.filter((v) => v == null).length;
  copyText(values.map((v) => v ?? '').join('\n'),
    `${ROWS.length} rows${blank ? ` (${blank} blank, they paste as empty cells)` : ''}: paste on the Mains row of the spreadsheet`, $('sh-msg'));
}

export function initSheet(reload) {
  $('sh-time').value = readTime();
  $('sh-time').addEventListener('change', (e) => {
    if (!e.target.value) return;
    localStorage.setItem(TIME_KEY, e.target.value);
    reload();
  });
  $('sh-copy').addEventListener('click', copyColumn);
  $('sh-table').addEventListener('change', (e) => { if (e.target.matches('.sh-in')) onTyped(e.target); });
  $('sh-table').addEventListener('keydown', (e) => {
    if (e.key !== 'Enter' || !e.target.matches('.sh-in')) return;
    // Enter goes down the column, as in a spreadsheet
    const col = [...$('sh-table').querySelectorAll(`.sh-in[data-m="${e.target.dataset.m}"]`)];
    (col[col.indexOf(e.target) + 1] || $('sh-copy')).focus();
  });
  $('sh-table').addEventListener('click', (e) => {
    const td = e.target.closest('[data-copy]');
    if (td) copyText(td.dataset.copy, td.dataset.copy, $('sh-msg'));
  });
}
