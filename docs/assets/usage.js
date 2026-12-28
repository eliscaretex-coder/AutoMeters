// "Usage by time": the water every meter used on a chosen day between two
// times (Irish time), one row per meter, with the time the machine was running.
//
// A reading says "this much water was used between since_at and created_at".
// - Whole readings inside the chosen times are simply added up.
// - A reading that is partly outside is shared out evenly over its time, and
//   the value is marked with ≈.
// - As in the rest of the page, a reading belongs to the day it arrived, so
//   00:00 to 24:00 here is the same number as in the daily chart.
import * as api from './api.js';
import { machinePeriods } from './running.js';
import { OFFLINE_AFTER_MIN, TIME_ZONE } from './config.js';
import {
  KIND_ORDER, KIND_LABEL, chRank, swatch, esc, dayKey, addDays, dayStart, hmFmt, fmtNoYear, nfL, nfM3, num, decimalMark, copyText,
} from './week.js';

const $ = (id) => document.getElementById(id);
const SILENT_MS = OFFLINE_AFTER_MIN * 60000;

// The UTC instant of an Irish day and time ('HH:MM').
function instant(day, hm) {
  const utc = Date.parse(`${day}T${hm}:00Z`);
  for (const t of [utc - 3600000, utc]) {  // summer time first, then winter time
    if (dayKey(new Date(t)) === day && hmFmt.format(new Date(t)) === hm) return t;
  }
  return utc;  // the hour skipped when the clocks go forward
}

// The chosen times as instants. An end at or before the start is on the next day
// (22:00 to 06:00 is a night shift, 00:00 to 00:00 a whole day).
export function rangeOf({ day, from, to }) {
  const endDay = to <= from ? addDays(day, 1) : day;
  return { from: instant(day, from), to: instant(endDay, to), endDay };
}

// The part of one reading used in [from, to): { litres, approx }.
export function shareOf(row, from, to) {
  const used = Number(row.used_l) || 0;
  const end = Date.parse(row.created_at);
  if (used <= 0) return { litres: 0, approx: false };
  const midnight = dayStart(dayKey(new Date(end))).getTime();
  const start = row.since_at ? Math.max(midnight, Date.parse(row.since_at)) : end;
  if (start >= end) return { litres: end >= from && end < to ? used : 0, approx: false };
  const inside = Math.min(end, to) - Math.max(start, from);
  if (inside <= 0) return { litres: 0, approx: false };
  return { litres: (used * inside) / (end - start), approx: inside < end - start };
}

// Returns { channels, rows: [{ device, use: { channel: { litres, approx } }, litres, approx, runMs, silent, later }] }
export async function computeUsage({ from, to }) {
  const iso = (t) => new Date(t).toISOString();
  const devices = await api.listDevices();
  const ids = devices.map((d) => d.id);
  const [totals, readings, periods] = await Promise.all([
    api.latestTotals(ids),
    api.readingsCovering({ ids, since: iso(from), until: iso(to), dayEnd: dayStart(addDays(dayKey(new Date(to - 1)), 1)).toISOString() }),
    machinePeriods({ devices, since: iso(from), until: iso(to) }).catch(() => []),  // no machine-running SQL yet
  ]);
  const stop = Math.min(to, Date.now());
  const channels = [...new Set([...totals, ...readings].map((r) => r.channel))].sort((a, b) => chRank(a) - chRank(b) || a.localeCompare(b));

  const rows = devices.map((device) => {
    const use = {};
    for (const t of totals) if (t.device_id === device.id) use[t.channel] = { litres: 0, approx: false };
    let silent = null;  // the longest time without contact that hides when the water was used
    let later = 0;      // litres of that silence counted on a later day
    for (const r of readings) {
      if (r.device_id !== device.id) continue;
      const u = (use[r.channel] ??= { litres: 0, approx: false });
      const part = shareOf(r, from, to);
      u.litres += part.litres;
      u.approx ||= part.approx;
      const a = Date.parse(r.since_at ?? r.created_at);
      const b = Date.parse(r.created_at);
      if (Number(r.used_l) > 0 && b - a > SILENT_MS) {
        if (!silent || b - a > silent.b - silent.a) silent = { a, b };
        if (b >= to && part.litres === 0) later += Number(r.used_l);
      }
    }
    const seen = device.last_seen ? Date.parse(device.last_seen) : null;
    if (seen != null && stop - seen > SILENT_MS) silent = { a: seen, b: null };
    const list = Object.values(use);
    const hidden = later > 0 && list.every((u) => !u.litres);  // all of it was silent: unknown, not 0
    const known = !hidden && ((seen != null && seen >= from && Date.parse(device.created_at) < to) || readings.some((r) => r.device_id === device.id));
    const mine = periods.filter((p) => p.device_id === device.id);
    const runMs = mine.length ? mine.filter((p) => p.state === 'running').reduce((s, p) => s +
      Math.max(0, Math.min(stop, p.ended_at ? Date.parse(p.ended_at) : stop) - Math.max(from, Date.parse(p.started_at))), 0) : null;
    return {
      device, use: known ? use : {}, known, runMs, silent, later, waiting: seen != null && seen < from,
      litres: known ? list.reduce((s, u) => s + u.litres, 0) : null,
      approx: list.some((u) => u.approx),
    };
  });
  rows.sort((a, b) => KIND_ORDER.indexOf(a.device.kind) - KIND_ORDER.indexOf(b.device.kind));  // keeps the page order inside a kind
  return { channels, rows };
}

// ---------------------------------------------------------------------------
// The "Usage by time" section
// ---------------------------------------------------------------------------
let current = null;  // { key (the chosen times), channels, lines } on screen
let loading = 0;

const dtFmt = new Intl.DateTimeFormat('en-IE', { timeZone: TIME_ZONE, weekday: 'short', day: 'numeric', month: 'short', hour: '2-digit', minute: '2-digit', hourCycle: 'h23' });
const at = (t) => dtFmt.format(new Date(t));
const fmtDur = (ms) => {
  const min = Math.round(ms / 60000);
  return min < 60 ? `${min} min` : `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
};
const about = (approx, text) => (approx ? `<span title="Part of a reading is outside the chosen times: shared out evenly">≈ ${text}</span>` : text);

function noteOf(r) {
  if (!r.known && !r.later) {
    if (r.silent) return `No data: last contact ${at(r.silent.a)}`;
    return r.device.last_seen && r.waiting ? 'Waiting for its next reading' : 'No data: not installed yet';
  }
  if (r.later) return `No contact ${at(r.silent.a)} to ${at(r.silent.b)}: ${nfL.format(r.later)} L of that time are counted when it came back`;
  if (r.silent) return r.silent.b ? `No contact ${at(r.silent.a)} to ${at(r.silent.b)}: estimated` : `No contact since ${at(r.silent.a)}`;
  return '';
}

// Table lines: the meters, then a total under each kind that has more than one.
function linesOf({ channels, rows }) {
  const out = [];
  for (const kind of KIND_ORDER) {
    const list = rows.filter((r) => r.device.kind === kind);
    list.forEach((r, i) => out.push({ ...r, name: r.device.name, note: noteOf(r), first: i === 0 && out.length > 0 }));
    const counted = list.filter((r) => r.known);
    if (counted.length < 2) continue;
    const use = {};
    for (const c of channels) {
      const has = counted.filter((r) => r.use[c]);
      if (has.length) use[c] = { litres: has.reduce((s, r) => s + r.use[c].litres, 0), approx: has.some((r) => r.use[c].approx) };
    }
    const ran = counted.filter((r) => r.runMs != null);
    out.push({
      name: `Total · ${KIND_LABEL[kind]}`, total: true, use, note: '',
      litres: counted.reduce((s, r) => s + r.litres, 0),
      approx: counted.some((r) => r.approx),
      runMs: ran.length ? ran.reduce((s, r) => s + r.runMs, 0) : null,
    });
  }
  return out;
}

function render(result, key) {
  const lines = linesOf(result);
  current = { key, channels: result.channels, lines };
  if (!lines.length) { $('ut-table').innerHTML = '<p class="empty">No meters yet.</p>'; return; }
  const ran = lines.some((l) => l.runMs != null);
  $('ut-table').innerHTML = `<table>
    <thead><tr><th>Meter</th>${result.channels.map((c) => `<th class="num">${swatch(c)} ${esc(c)} (L)</th>`).join('')}<th class="num">Total (L)</th><th class="num">Total (m³)</th>${ran ? '<th class="num">Running</th>' : ''}</tr></thead>
    <tbody>${lines.map((l) => `<tr class="${[l.first && 'group-start', l.total && 'ut-total'].filter(Boolean).join(' ')}">
      <td>${esc(l.name)}${l.note ? `<div class="ut-note">${esc(l.note)}</div>` : ''}</td>
      ${result.channels.map((c) => `<td class="num">${l.use[c] ? about(l.use[c].approx, nfL.format(l.use[c].litres)) : '–'}</td>`).join('')}
      <td class="num"><b>${l.litres == null ? '–' : about(l.approx, nfL.format(l.litres))}</b></td>
      <td class="num">${l.litres == null ? '–' : about(l.approx, nfM3.format(l.litres / 1000))}</td>
      ${ran ? `<td class="num">${l.runMs == null ? '–' : fmtDur(l.runMs)}</td>` : ''}</tr>`).join('')}</tbody>
  </table>`;
}

function empty(text) {
  current = null;
  $('ut-table').innerHTML = `<p class="empty">${esc(text)}</p>`;
}

const chosen = () => ({ day: $('ut-day').value, from: $('ut-from').value, to: $('ut-to').value });

export async function loadUsage() {
  if ($('usage-time').hidden) return;  // loaded only while open
  const job = ++loading;
  $('ut-day').max = dayKey(new Date());
  const pick = chosen();
  if (!pick.day || !pick.from || !pick.to) { $('ut-range').textContent = ''; empty('Choose a day and both times.'); return; }
  const range = rangeOf(pick);
  const key = `${range.from}|${range.to}`;
  const now = Date.now();
  const endText = pick.to === '00:00' ? '24:00' : `${range.endDay !== pick.day ? `${fmtNoYear(range.endDay)} ` : ''}${pick.to}`;
  $('ut-range').textContent = `${fmtNoYear(pick.day)}, ${pick.from} to ${endText} (${fmtDur(range.to - range.from)})${range.from < now && range.to > now ? ', so far' : ''}`;
  if (range.from >= now) { empty('This time has not come yet.'); return; }
  if (!current || current.key !== key) $('ut-table').innerHTML = '<p class="empty">Loading…</p>';
  try {
    const result = await computeUsage(range);
    if (job === loading) render(result, key);  // else other times were picked meanwhile
  } catch (err) {
    console.error(err);
    if (job === loading) empty(`Could not load this time (${err.message}).`);
  }
}

function toggle(open) {
  $('usage-time').hidden = !open;
  $('ut-open').setAttribute('aria-expanded', String(open));
  $('ut-open').classList.toggle('active', open);
  if (open) loadUsage();
}

export function clearUsage() {
  loading++;  // drop an answer still on its way
  toggle(false);
  current = null;
  $('ut-table').innerHTML = '';
}

function copyTable() {
  if (!current) return;
  const { channels, lines } = current;
  const n = (v, dp) => (v == null ? '' : num(v, dp).replace('.', decimalMark()));
  const text = [
    ['Meter', ...channels.map((c) => `${c} (L)`), 'Total (L)', 'Total (m³)', 'Running (min)'],
    ...lines.map((l) => [l.name, ...channels.map((c) => n(l.use[c]?.litres, 1)), n(l.litres, 1), n(l.litres == null ? null : l.litres / 1000, 3), n(l.runMs == null ? null : l.runMs / 60000, 0)]),
  ].map((r) => r.join('\t')).join('\n');
  copyText(text, `the table (${lines.length} rows): paste it into the spreadsheet`, $('ut-msg'));
}

// Starts on the last full hour.
const lastHour = Date.now() - 3600000;
const hourOf = (t) => `${hmFmt.format(new Date(t)).slice(0, 2)}:00`;
$('ut-day').value = dayKey(new Date(lastHour));
$('ut-from').value = hourOf(lastHour);
$('ut-to').value = hourOf(lastHour + 3600000);

$('ut-open').addEventListener('click', () => toggle($('usage-time').hidden));
$('ut-close').addEventListener('click', () => { toggle(false); $('ut-open').focus(); });
['ut-day', 'ut-from', 'ut-to'].forEach((id) => $(id).addEventListener('change', loadUsage));
$('ut-all').addEventListener('click', () => { $('ut-from').value = $('ut-to').value = '00:00'; loadUsage(); });
$('ut-copy').addEventListener('click', copyTable);
