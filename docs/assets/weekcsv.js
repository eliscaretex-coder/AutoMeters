// "Download week CSV": one whole Monday-to-Sunday week (Irish time) for every meter.
// For each meter input there is one row per day and one "Week" row with:
//   the value at the start, the value at the end and the usage,
//   in litres, in m³ and as the counter (pulses, same as the 7111).
// Start of a day = last reading before its midnight; end = last reading up to
// the next midnight. Usage counts only real usage (count adjustments are left
// out, as in the rest of the page), so end − start can differ after an adjustment.
import { TIME_ZONE } from './config.js';
import * as api from './api.js';

const WEEKS_OFFERED = 12;
const $ = (id) => document.getElementById(id);

const KIND_ORDER = ['washer', 'boiler', 'canteen', 'other'];
const CH_ORDER = ['Cold', 'Warm', 'Hot'];
const chRank = (c) => { const i = CH_ORDER.indexOf(c); return i < 0 ? 99 : i; };

// Calendar days as 'YYYY-MM-DD' keys (Irish dates)
const dayKey = (d) => new Intl.DateTimeFormat('en-CA', { timeZone: TIME_ZONE }).format(d);
const keyDate = (key) => new Date(`${key}T12:00:00Z`);
const addDays = (key, n) => { const d = keyDate(key); d.setUTCDate(d.getUTCDate() + n); return d.toISOString().slice(0, 10); };
const mondayOf = (key) => addDays(key, -((keyDate(key).getUTCDay() + 6) % 7));
const hmFmt = new Intl.DateTimeFormat('en-GB', { timeZone: TIME_ZONE, hour: '2-digit', minute: '2-digit', hourCycle: 'h23' });
// The UTC instant of Irish midnight at the start of a day (00:00 or 23:00 UTC the day before)
function dayStart(key) {
  for (const iso of [`${addDays(key, -1)}T23:00:00Z`, `${key}T00:00:00Z`]) {
    const d = new Date(iso);
    if (dayKey(d) === key && hmFmt.format(d) === '00:00') return d;
  }
  return new Date(`${key}T00:00:00Z`);
}
const fmtShort = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'short', day: 'numeric', month: 'short', year: 'numeric', timeZone: 'UTC' }).format(keyDate(key));
const weekdayName = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'long', timeZone: 'UTC' }).format(keyDate(key));

// Numbers without thousands separators: Excel reads them as numbers.
const num = (v, dp) => (v == null || Number.isNaN(Number(v)) ? '' : String(Number(Number(v).toFixed(dp))));
const cell = (v) => (v == null ? '' : /[",\n]/.test(String(v)) ? `"${String(v).replace(/"/g, '""')}"` : String(v));

function fillWeeks() {
  const sel = $('csv-week');
  const mon = mondayOf(dayKey(new Date()));
  const opts = [];
  for (let i = 0; i < WEEKS_OFFERED; i++) {
    const from = addDays(mon, -7 * i);
    const label = `${fmtShort(from)} – ${fmtShort(addDays(from, 6))}${i === 0 ? ' (this week, so far)' : ''}`;
    opts.push(`<option value="${from}">${label}</option>`);
  }
  const keep = sel.value;
  sel.innerHTML = opts.join('');
  // Default: last week, the most recent complete one
  sel.value = [...sel.options].some((o) => o.value === keep) && keep ? keep : addDays(mon, -7);
}

export async function buildWeekCsv(monday) {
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

  const header = ['meter', 'kind', 'channel', 'period', 'date', 'day',
    'start_l', 'end_l', 'used_l', 'start_m3', 'end_m3', 'used_m3', 'start_counter', 'end_counter', 'used_counter'];
  const out = [header.join(',')];
  const line = (d, ch, period, date, day, s, e, usedL, usedP) => out.push([
    d.name, d.kind, ch, period, date, day,
    num(s?.litres, 3), num(e?.litres, 3), num(usedL, 3),
    num(s?.litres != null ? s.litres / 1000 : null, 6), num(e?.litres != null ? e.litres / 1000 : null, 6), num(usedL != null ? usedL / 1000 : null, 6),
    num(s?.pulses, 0), num(e?.pulses, 0), num(usedP, 0),
  ].map(cell).join(','));

  for (const [k, x] of order) {
    const d = devById.get(x.deviceId);
    const list = byInput.get(k);
    let last = before.get(k);  // latest reading so far
    let weekStart = last;
    let weekUsedL = 0; let weekUsedP = 0; let any = false;
    let i = 0;
    for (let n = 0; n < 7; n++) {
      if (bounds[n] > nowIso) break;  // future days of this week: nothing to say yet
      const start = last;
      let usedL = 0; let usedP = 0; let seen = false;
      for (; i < list.length && list[i].created_at < bounds[n + 1]; i++) {
        const r = list[i];
        if (r.used_l != null) {
          usedL += Number(r.used_l) || 0;
          if (last?.pulses != null && r.pulses != null) usedP += Math.max(0, Number(r.pulses) - Number(last.pulses));
        }
        last = r; seen = true;
        if (!weekStart) weekStart = r;  // meter installed during the week
      }
      // A meter that had no reading yet on this day: leave the row empty
      const has = start || seen;
      line(d, x.channel, 'day', days[n], weekdayName(days[n]), start || (seen ? list.find((r) => r.created_at >= bounds[n]) : null),
        has ? last : null, has ? usedL : null, has ? usedP : null);
      if (has) { weekUsedL += usedL; weekUsedP += usedP; any = true; }
    }
    line(d, x.channel, 'week', `${days[0]} to ${days[6]}`, 'Monday to Sunday', weekStart, any ? last : null,
      any ? weekUsedL : null, any ? weekUsedP : null);
  }
  return out.join('\r\n');
}

async function download() {
  const btn = $('csv-week-btn');
  const monday = $('csv-week').value;
  btn.disabled = true;
  const label = btn.textContent;
  btn.textContent = 'Preparing…';
  try {
    const csv = await buildWeekCsv(monday);
    const a = document.createElement('a');
    // BOM so Excel opens the file as UTF-8 (m³)
    a.href = URL.createObjectURL(new Blob(['﻿', csv], { type: 'text/csv;charset=utf-8' }));
    a.download = `water-week-${monday}.csv`;
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
    $('csv-week-msg').textContent = '';
  } catch (err) {
    console.error(err);
    $('csv-week-msg').textContent = `Download failed (${err.message}).`;
  } finally {
    btn.disabled = false;
    btn.textContent = label;
  }
}

if ($('csv-week')) {
  fillWeeks();
  $('csv-week').addEventListener('focus', fillWeeks);  // the page can stay open across a Monday
  $('csv-week-btn').addEventListener('click', download);
  // The box is hidden until "Download CSV" is clicked
  const toggle = (open) => {
    $('csv-box').hidden = !open;
    $('csv-open').setAttribute('aria-expanded', String(open));
    if (open) { fillWeeks(); $('csv-week').focus(); }
  };
  $('csv-open').addEventListener('click', () => toggle($('csv-box').hidden));
  $('csv-close').addEventListener('click', () => toggle(false));
}
