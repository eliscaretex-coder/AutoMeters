import { TIME_ZONE, OFFLINE_AFTER_MIN, MOTOR_SIGNAL_WASHERS, MOTOR_MIN_RUN_MIN } from './config.js';
import * as api from './api.js';
import { isMotorSignal, machinePeriods, runNow as loadRunNow } from './running.js';
import * as auth from './auth.js';
import { renderStackedBars, renderDayLines } from './chart.js';
import { loadWeek, showWeek, clearWeek } from './week.js';
import { loadUsage, clearUsage } from './usage.js';

// Known meter inputs, in a fixed order with fixed colors (same as the Atom screen).
// Any other channel name (e.g. "Water" on the boiler or canteen meter) uses --water.
const KNOWN = { Cold: '--cold', Warm: '--warm', Hot: '--hot' };
const ORDER = ['Cold', 'Warm', 'Hot'];
const channelVar = (name) => KNOWN[name] || '--water';
const sortChannels = (names) => [...names].sort((a, b) => {
  const ia = ORDER.indexOf(a); const ib = ORDER.indexOf(b);
  return (ia < 0 ? 99 : ia) - (ib < 0 ? 99 : ib) || a.localeCompare(b);
});

const KIND_LABEL = { washer: 'Washing machines', boiler: 'Boiler', canteen: 'Canteen', other: 'Other meters' };
const KIND_ORDER = ['washer', 'boiler', 'canteen', 'other'];
const ALL_WASHERS = 'washers';

// Weeks run Monday to Sunday (Irish time). Period buttons pick whole weeks.
const PERIODS = {
  week: { label: 'This week', weeksBack: 0, last: false },
  last: { label: 'Last week', weeksBack: 1, last: true },
  w4: { label: 'Last 4 weeks', weeksBack: 3, last: false },
  w12: { label: 'Last 12 weeks', weeksBack: 11, last: false },
};
const WEEKS_SHOWN = 12;  // rows in the weekly table (also the oldest day loaded)

const UNIT_KEY = 'autometers.chartUnit';  // the unit is remembered on this device

const state = { unit: localStorage.getItem(UNIT_KEY) === 'm3' ? 'm3' : 'L', dailyArgs: null, dayData: null, period: 'week', selection: ALL_WASHERS, devices: [], chartArgs: null, day: null, dayArgs: null, channels: [], runNow: new Map() };
const $ = (id) => document.getElementById(id);

// ---------------------------------------------------------------------------
// Formatting
// ---------------------------------------------------------------------------
const nf0 = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 0 });
const nf1 = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 1 });
const fmtL = (v) => {
  if (v == null || Number.isNaN(Number(v))) return '–';
  const n = Number(v);
  return `${nf0.format(n)} L`;  // always litres, so every meter and inlet uses the same unit
};
// The two charts (with their tables and totals) are in L or m³, as picked with the unit buttons.
const nfM3 = new Intl.NumberFormat('en-IE', { minimumFractionDigits: 3, maximumFractionDigits: 3 });
const nfM3Tick = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 5 });
const fmtM3 = (v) => `${nfM3.format(v / 1000)} m³`;
const fmtUsed = (v) => (state.unit === 'm3' ? fmtM3(v) : fmtL(v));
const fmtTick = (v) => (state.unit === 'm3'
  ? `${nfM3Tick.format(v / 1000)} m³`
  : `${(v < 10 ? nf1 : nf0).format(v)} L`);  // 2.5 L, not "3 L"
const dtFmt = new Intl.DateTimeFormat('en-IE', { timeZone: TIME_ZONE, day: '2-digit', month: 'short', hour: '2-digit', minute: '2-digit' });
const nfInt = new Intl.NumberFormat('en-IE', { maximumFractionDigits: 0, useGrouping: false });
const fmtCount = (v) => (v == null || Number.isNaN(Number(v)) ? '–' : nfInt.format(Number(v)));
const dayKey = (d) => new Intl.DateTimeFormat('en-CA', { timeZone: TIME_ZONE }).format(d); // YYYY-MM-DD
const keyDate = (key) => new Date(`${key}T12:00:00Z`);
const fmtDay = (key, short) => new Intl.DateTimeFormat('en-IE', short
  ? { day: 'numeric', month: 'short', timeZone: 'UTC' }
  : { weekday: 'short', day: 'numeric', month: 'short', year: 'numeric', timeZone: 'UTC' }).format(keyDate(key));
const fmtWeekday = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'short', day: 'numeric', timeZone: 'UTC' }).format(keyDate(key));
const fmtShort = (key) => new Intl.DateTimeFormat('en-IE', { weekday: 'short', day: 'numeric', month: 'short', timeZone: 'UTC' }).format(keyDate(key));
const fmtRange = (from, to) => `${fmtShort(from)} – ${fmtShort(to)}`;

// Calendar days as 'YYYY-MM-DD' keys (Irish dates), so no time zone maths is needed.
const addDays = (key, n) => {
  const d = keyDate(key);
  d.setUTCDate(d.getUTCDate() + n);
  return d.toISOString().slice(0, 10);
};
const mondayOf = (key) => addDays(key, -((keyDate(key).getUTCDay() + 6) % 7));
const todayKey = () => dayKey(new Date());
const thisMonday = () => mondayOf(todayKey());

// First and last day of the selected period (whole Monday-to-Sunday weeks).
function periodRange(period) {
  const p = PERIODS[period];
  const mon = thisMonday();
  const from = addDays(mon, -7 * p.weeksBack);
  const to = p.last ? addDays(mon, -1) : addDays(mon, 6);
  return { from, to };
}
const ago = (iso) => {
  const min = Math.round((Date.now() - new Date(iso).getTime()) / 60000);
  if (min < 1) return 'just now';
  if (min < 60) return `${min} min ago`;
  if (min < 48 * 60) return `${Math.round(min / 60)} h ago`;
  return `${Math.round(min / 1440)} days ago`;
};
const esc = (s) => String(s ?? '').replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
const swatch = (name) => `<span class="swatch" style="background:var(${channelVar(name)})"></span>`;

function notice(html) {
  const n = $('notice');
  n.hidden = !html;
  n.innerHTML = html || '';
}

// ---------------------------------------------------------------------------
// Selection helpers
// ---------------------------------------------------------------------------
function selectedDevices() {
  if (state.selection === ALL_WASHERS) return state.devices.filter((d) => d.kind === 'washer');
  return state.devices.filter((d) => String(d.id) === state.selection);
}
const selectionLabel = () => (state.selection === ALL_WASHERS
  ? 'all washing machines'
  : selectedDevices()[0]?.name || '');

function fillSelect() {
  const sel = $('machine');
  const groups = KIND_ORDER
    .map((k) => [k, state.devices.filter((d) => d.kind === k)])
    .filter(([, list]) => list.length);
  sel.innerHTML = `<option value="${ALL_WASHERS}">All washing machines</option>` + groups.map(([k, list]) =>
    `<optgroup label="${KIND_LABEL[k]}">${list.map((d) => `<option value="${d.id}">${esc(d.name)}</option>`).join('')}</optgroup>`).join('');
  if (![...sel.options].some((o) => o.value === state.selection)) state.selection = ALL_WASHERS;
  sel.value = state.selection;
}

// Every day from..to, zero-filled, summed per channel over the given rows.
function dailySeries(rows, from, to, channels) {
  const map = new Map();
  for (let key = from; key <= to; key = addDays(key, 1)) {
    map.set(key, Object.fromEntries([['day', key], ...channels.map((c) => [c, 0])]));
  }
  for (const r of rows) {
    const t = map.get(r.day);
    if (t && r.channel in t) t[r.channel] += Number(r.used_l) || 0;
  }
  return [...map.values()];
}

// Litres per channel used from..to (inclusive), over the given rows.
function usageBetween(rows, from, to, channels) {
  const out = Object.fromEntries(channels.map((c) => [c, 0]));
  for (const r of rows) {
    if (r.day >= from && r.day <= to && r.channel in out) out[r.channel] += Number(r.used_l) || 0;
  }
  return out;
}
const sumOf = (obj) => Object.values(obj).reduce((a, b) => a + b, 0);

// ---------------------------------------------------------------------------
// Rendering
// ---------------------------------------------------------------------------
// "Running since 14:05" / "Stopped since ..." / "Switched off since ..." for a card
const RUN_WORD = { running: 'Running', stopped: 'Stopped', off: 'Switched off' };
function runLine(id) {
  const r = state.runNow.get(id);
  if (!r) return '';
  const since = dayKey(new Date(r.started_at)) === todayKey() ? hmFmt.format(new Date(r.started_at)) : dtFmt.format(new Date(r.started_at));
  return `<div class="run-now ${r.state === 'running' ? 'on' : r.state === 'off' ? 'pwr' : ''}">${RUN_WORD[r.state] || r.state} since ${since}</div>`;
}

function renderDevices(totals, weekRows) {
  const box = $('devices');
  if (!state.devices.length) {
    box.innerHTML = '<p class="empty">No meters yet. They appear here after their first send.</p>';
    return;
  }
  const week = new Map();
  for (const r of weekRows) {
    const k = `${r.device_id}|${r.channel}`;
    week.set(k, (week.get(k) || 0) + (Number(r.used_l) || 0));
  }
  const card = (d) => {
    const mine = totals.filter((t) => t.device_id === d.id);
    const channels = sortChannels(mine.map((t) => t.channel));
    const offline = !d.last_seen || Date.now() - new Date(d.last_seen) > OFFLINE_AFTER_MIN * 60000;
    const rows = channels.map((c) => {
      const t = mine.find((x) => x.channel === c);
      return `
      <span class="inlet">${swatch(c)}${esc(c)}</span>
      <span class="num">${fmtL(week.get(`${d.id}|${c}`) ?? 0)}</span>
      <span class="num">${fmtL(t?.litres)}</span>
      <span class="num counter" title="Pulses counted: should match the 7111 counter">${fmtCount(t?.pulses)}</span>`;
    }).join('');
    return `
      <article class="card${String(d.id) === state.selection ? ' selected' : ''}" data-id="${d.id}" tabindex="0" role="button" aria-label="Show ${esc(d.name)}">
        <div class="card-head">
          <h3 title="${esc(d.name)}">${esc(d.name)}</h3>
          <span class="status ${offline ? 'off' : ''}">${d.last_seen ? (offline ? 'Offline · ' : '') + ago(d.last_seen) : 'never'}</span>
        </div>
        <div class="inlets">
          <span class="hdr">Inlet</span><span class="hdr num" title="Monday to Sunday">This week</span><span class="hdr num" title="Accumulated since installed">Total</span><span class="hdr num" title="Pulses counted: compare with the 7111">Counter</span>
          ${rows || '<span class="muted small">No readings yet</span><span></span><span></span><span></span>'}
        </div>
        ${runLine(d.id)}
        <div class="card-foot">Wi-Fi ${d.rssi ?? '–'} dBm · firmware ${esc(d.fw || '–')}</div>
      </article>`;
  };
  box.innerHTML = KIND_ORDER
    .map((k) => [k, state.devices.filter((d) => d.kind === k)])
    .filter(([, list]) => list.length)
    .map(([k, list]) => `<h3 class="group">${KIND_LABEL[k]}</h3><div class="cards">${list.map(card).join('')}</div>`)
    .join('');
  box.querySelectorAll('.card').forEach((c) => {
    const pick = () => { state.selection = c.dataset.id; $('machine').value = state.selection; load({ week: false }); $('daily-title').scrollIntoView({ behavior: 'smooth', block: 'start' }); };
    c.addEventListener('click', pick);
    c.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); pick(); } });
  });
}

// One row per Monday-to-Sunday week, newest first.
function renderWeekly(rows, channels) {
  const mon = thisMonday();
  const weeks = [];
  for (let i = 0; i < WEEKS_SHOWN; i++) {
    const from = addDays(mon, -7 * i);
    const to = addDays(from, 6);
    weeks.push({ from, to, use: usageBetween(rows, from, to, channels) });
  }
  const multi = channels.length > 1;
  $('weekly-title').textContent = `Weekly usage · ${selectionLabel()}`;
  $('weekly').innerHTML = `<table>
    <thead><tr><th>Week</th>${channels.map((c) => `<th class="num">${esc(c)}</th>`).join('')}${multi ? '<th class="num">Total</th>' : ''}</tr></thead>
    <tbody>${weeks.map((w, i) => `<tr class="pick${i === 0 ? ' current' : ''}" data-week="${w.from}" tabindex="0" title="Open in Week close"><td>${fmtRange(w.from, w.to)}${i === 0 ? ' <span class="muted small">(this week, so far)</span>' : ''}</td>${channels.map((c) => `<td class="num">${fmtL(w.use[c])}</td>`).join('')}${multi ? `<td class="num"><b>${fmtL(sumOf(w.use))}</b></td>` : ''}</tr>`).join('')}</tbody>
  </table>`;
  $('weekly').querySelectorAll('tr.pick').forEach((tr) => {
    tr.addEventListener('click', () => showWeek(tr.dataset.week));
    tr.addEventListener('keydown', (e) => { if (e.key === 'Enter') showWeek(tr.dataset.week); });
  });
}

function renderDaily(series, channels, range) {
  state.dailyArgs = [series, channels, range];
  const seriesDef = channels.map((c) => ({ key: c, label: c, cssVar: channelVar(c) }));
  const oneWeek = series.length <= 7;
  const tick = (key, short) => (short ? (oneWeek ? fmtWeekday(key) : fmtDay(key, true)) : fmtDay(key));
  state.chartArgs = {
    rows: series, series: seriesDef, formatValue: fmtUsed, formatTick: fmtTick, formatDay: tick,
    onPick: (r) => { pickDay(r.day); $('dayview-title').scrollIntoView({ behavior: 'smooth', block: 'start' }); },
  };
  $('daily-title').textContent = `Daily usage · ${selectionLabel()}`;
  $('legend').innerHTML = channels.length > 1 ? channels.map((c) => `<span>${swatch(c)}${esc(c)}</span>`).join('') : '';
  renderStackedBars($('chart'), state.chartArgs);

  const sums = Object.fromEntries(channels.map((c) => [c, series.reduce((s, r) => s + r[c], 0)]));
  const all = Object.values(sums).reduce((a, b) => a + b, 0);
  $('period-total').textContent = `${PERIODS[state.period].label} (${fmtRange(range.from, range.to)}): ${fmtUsed(all)}` +
    (channels.length > 1 ? ` (${channels.map((c) => `${c.toLowerCase()} ${fmtUsed(sums[c])}`).join(', ')}).` : '.');

  $('daily-table').innerHTML = `<table>
    <thead><tr><th>Day</th>${channels.map((c) => `<th class="num">${esc(c)}</th>`).join('')}${channels.length > 1 ? '<th class="num">Total</th>' : ''}</tr></thead>
    <tbody>${[...series].reverse().map((r) => `<tr><td>${fmtDay(r.day)}</td>${channels.map((c) => `<td class="num">${fmtUsed(r[c])}</td>`).join('')}${channels.length > 1 ? `<td class="num">${fmtUsed(channels.reduce((s, c) => s + r[c], 0))}</td>` : ''}</tr>`).join('')}</tbody>
  </table>`;
}

function renderRecent(rows) {
  if (!rows.length) {
    $('recent').innerHTML = '<p class="empty">No readings yet.</p>';
    return;
  }
  const names = new Map(state.devices.map((d) => [d.id, d.name]));
  const byReading = new Map();
  for (const r of rows) {
    if (!byReading.has(r.reading_id)) byReading.set(r.reading_id, { ...r, ch: [] });
    byReading.get(r.reading_id).ch.push(r);
  }
  const list = [...byReading.values()].slice(0, 50);
  const cell = (ch, field) => sortChannels(ch.map((c) => c.channel)).map((name) => {
    const c = ch.find((x) => x.channel === name);
    const v = c[field];
    return `<span class="pair">${swatch(name)}${field === 'pulses' ? fmtCount(v) : v == null ? '–' : `<span class="both">${fmtL(v)}<span class="muted">${fmtM3(v)}</span></span>`}</span>`;
  }).join('');
  $('recent').innerHTML = `<table>
    <thead><tr><th>Time</th><th>Meter</th><th>Totals</th><th>Counter (7111)</th><th>Used since previous</th></tr></thead>
    <tbody>${list.map((r) => `<tr>
      <td>${dtFmt.format(new Date(r.created_at))}</td><td>${esc(names.get(r.device_id) || r.device_id)}</td>
      <td>${cell(r.ch, 'litres')}</td><td>${cell(r.ch, 'pulses')}</td><td>${cell(r.ch, 'used_l')}</td></tr>`).join('')}</tbody>
  </table>`;
}

// ---------------------------------------------------------------------------
// One day: litres used since midnight, one line per inlet
// Each reading adds the usage since the previous reading at the time it was
// sent, so the detail depends on how often the meter sends.
// ---------------------------------------------------------------------------
const hmFmt = new Intl.DateTimeFormat('en-GB', { timeZone: TIME_ZONE, hour: '2-digit', minute: '2-digit', hourCycle: 'h23' });
const minuteOf = (iso) => { const [h, mi] = hmFmt.format(new Date(iso)).split(':').map(Number); return h * 60 + mi; };
const hourOf = (iso) => Math.floor(minuteOf(iso) / 60);
const hourLabel = (h) => `${String(h).padStart(2, '0')}:00`;
const timeLabel = (t) => `${String(Math.floor(t / 60)).padStart(2, '0')}:${String(t % 60).padStart(2, '0')}`;  // 1440 -> 24:00

async function loadDay() {
  const day = state.day || todayKey();
  state.day = day;
  state.dayData = null;  // until this day is loaded, the unit buttons must not redraw the old one
  $('day').value = day;
  $('day').max = todayKey();
  $('day-next').disabled = day >= todayKey();
  const ids = selectedDevices().map((d) => d.id);
  const channels = state.channels;
  $('dayview-title').textContent = `During the day · ${selectionLabel()}`;
  if (!ids.length) { $('day-chart').innerHTML = '<p class="empty">No meters selected.</p>'; return; }
  try {
    // Irish midnight is 23:00 or 00:00 UTC: load a little either side, then keep the Irish day.
    const since = `${addDays(day, -1)}T22:00:00Z`;
    const until = `${addDays(day, 1)}T02:00:00Z`;
    const rows = [];
    for (let offset = 0; ; offset += 1000) {
      const page = await api.channelUsage({ ids, since, until, limit: 1000, offset });
      rows.push(...page);
      if (page.length < 1000) break;
    }
    if (state.day !== day) return;  // another day was picked meanwhile
    const mine = rows.filter((r) => dayKey(new Date(r.created_at)) === day);
    const hours = Array.from({ length: 24 }, (_, h) => Object.fromEntries([['day', h], ...channels.map((c) => [c, 0])]));
    for (const r of mine) {
      const t = hours[hourOf(r.created_at)];
      if (t && r.channel in t) t[r.channel] += Number(r.used_l) || 0;
    }
    // Running total since midnight per inlet (all selected meters added up)
    const isToday = day === todayKey();
    const endT = isToday ? minuteOf(new Date().toISOString()) : 1440;
    const ordered = [...mine].sort((a, b) => (a.created_at < b.created_at ? -1 : 1));
    // A reading is stored only when the totals change, so a row says "this water
    // was used between since_at (last send with the old totals) and created_at":
    // keep the line flat until since_at.
    const dayStart = dayStartMs(day);
    const lineSeries = channels.map((c) => {
      const points = [{ t: 0, v: 0 }];
      let acc = 0;
      for (const r of ordered) {
        if (r.channel !== c) continue;
        const used = Number(r.used_l) || 0;
        if (used && r.since_at && new Date(r.since_at).getTime() > dayStart) {
          const t0 = minuteOf(r.since_at);
          if (t0 > points[points.length - 1].t) points.push({ t: t0, v: acc });
        }
        acc += used;
        points.push({ t: minuteOf(r.created_at), v: acc });
      }
      points.push({ t: endT, v: acc });
      return { label: c, cssVar: channelVar(c), points };
    });
    state.dayData = { day, channels, hours, lineSeries, endT };
    renderDay();
    loadRun(day, ids);
  } catch (err) {
    console.error(err);
    $('day-chart').innerHTML = `<p class="empty">Could not load this day (${esc(err.message)}).</p>`;
  }
}

function renderDay() {
  const { day, channels, hours, lineSeries, endT } = state.dayData;
  state.dayArgs = { series: lineSeries, formatValue: fmtUsed, formatTick: fmtTick, formatTime: timeLabel, endT, ariaLabel: 'Water used since midnight, one line per inlet' };
  $('day-legend').innerHTML = channels.length > 1 ? channels.map((c) => `<span>${swatch(c)}${esc(c)}</span>`).join('') : '';
  renderDayLines($('day-chart'), state.dayArgs);

  const sums = Object.fromEntries(channels.map((c) => [c, hours.reduce((a, r) => a + r[c], 0)]));
  $('day-total').textContent = `${fmtDay(day)}: ${fmtUsed(sumOf(sums))}` +
    (channels.length > 1 ? ` (${channels.map((c) => `${c.toLowerCase()} ${fmtUsed(sums[c])}`).join(', ')})` : '') +
    '. The lines show the water used since midnight; each step is a reading sent by the meter.';

  const multi = channels.length > 1;
  const used = hours.filter((r) => channels.some((c) => r[c] > 0));
  $('day-table').innerHTML = used.length ? `<table>
    <thead><tr><th>Hour</th>${channels.map((c) => `<th class="num">${esc(c)}</th>`).join('')}${multi ? '<th class="num">Total</th>' : ''}</tr></thead>
    <tbody>${used.map((r) => `<tr><td>${hourLabel(r.day)}–${hourLabel((r.day + 1) % 24)}</td>${channels.map((c) => `<td class="num">${fmtUsed(r[c])}</td>`).join('')}${multi ? `<td class="num">${fmtUsed(channels.reduce((a, c) => a + r[c], 0))}</td>` : ''}</tr>`).join('')}</tbody>
  </table>` : '<p class="empty">No water used on this day.</p>';
}

// ---------------------------------------------------------------------------
// One day: when each machine was running, stopped or switched off
// ---------------------------------------------------------------------------
// The UTC instant of Irish midnight at the start of day key (00:00 or 23:00 UTC the day before).
function dayStartMs(key) {
  for (const iso of [`${addDays(key, -1)}T23:00:00Z`, `${key}T00:00:00Z`]) {
    const d = new Date(iso);
    if (dayKey(d) === key && hmFmt.format(d) === '00:00') return d.getTime();
  }
  return new Date(`${key}T00:00:00Z`).getTime();
}
const fmtDur = (ms) => {
  const min = Math.round(ms / 60000);
  if (min < 60) return `${min} min`;
  return `${Math.floor(min / 60)} h ${String(min % 60).padStart(2, '0')} min`;
};

async function loadRun(day, ids) {
  const box = $('run-box');
  const start = dayStartMs(day);
  const end = dayStartMs(addDays(day, 1));
  let periods;
  try {
    periods = await machinePeriods({ devices: selectedDevices().filter((d) => ids.includes(d.id)), since: new Date(start).toISOString(), until: new Date(end).toISOString() });
  } catch (err) {
    console.warn('Machine running periods not available', err);  // SQL not run yet: hide the block
    box.hidden = true;
    return;
  }
  if (state.day !== day) return;
  const now = Date.now();
  const stop = Math.min(end, now);  // nothing is known after now
  const byDev = new Map();
  for (const p of periods) {
    const a = Math.max(start, new Date(p.started_at).getTime());
    const b = Math.min(stop, p.ended_at ? new Date(p.ended_at).getTime() : stop);
    if (b <= a) continue;
    if (!byDev.has(p.device_id)) byDev.set(p.device_id, []);
    byDev.get(p.device_id).push({ state: p.state, a, b, startedBefore: new Date(p.started_at).getTime() < start });
  }
  const devs = selectedDevices().filter((d) => byDev.has(d.id));
  box.hidden = !devs.length;
  if (!devs.length) return;

  const span = end - start;
  const pct = (t) => `${(((t - start) / span) * 100).toFixed(3)}%`;
  const hm = (t) => (t >= end ? '24:00' : hmFmt.format(new Date(t)));
  const ticks = [0, 6, 12, 18, 24].map((h) => `<span style="left:${(h / 24) * 100}%">${String(h).padStart(2, '0')}:00</span>`).join('');
  const rows = devs.map((d) => {
    const list = byDev.get(d.id);
    const sum = (st) => list.filter((x) => x.state === st).reduce((s, x) => s + x.b - x.a, 0);
    const cycles = list.filter((x) => x.state === 'running').length;
    const segs = list.map((x) => `<div class="run-seg ${x.state}" style="left:${pct(x.a)};width:${pct(start + x.b - x.a)}" title="${RUN_WORD[x.state]} ${hm(x.a)}–${hm(x.b)} (${fmtDur(x.b - x.a)})"></div>`).join('');
    const off = sum('off');
    return `<div class="run-row">
      <div class="run-name" title="${esc(d.name)}">${esc(d.name)}</div>
      <div class="run-bar" role="img" aria-label="${esc(d.name)}: running ${fmtDur(sum('running'))}">${segs}</div>
      <div class="run-axis">${ticks}</div>
      <div class="run-sum">Running <b>${fmtDur(sum('running'))}</b> · ${cycles} time${cycles === 1 ? '' : 's'} · stopped ${fmtDur(sum('stopped'))}${off ? ` · switched off ${fmtDur(off)}` : ''}</div>
      <details class="run-list"><summary>Times</summary><table><thead><tr><th>From</th><th>To</th><th>State</th><th class="num">Duration</th></tr></thead><tbody>
        ${list.map((x) => `<tr><td>${x.startedBefore ? '(before) ' : ''}${hm(x.a)}</td><td>${x.b >= stop && stop === now ? 'now' : hm(x.b)}</td><td>${RUN_WORD[x.state]}</td><td class="num">${fmtDur(x.b - x.a)}</td></tr>`).join('')}
      </tbody></table></details>
    </div>`;
  }).join('');
  $('run-rows').innerHTML = `<div class="run-legend"><span><i class="on"></i>Running</span><span><i class="off"></i>Stopped</span><span><i class="pwr"></i>Switched off</span><span><i class="unk"></i>No data</span></div>${rows}`;
  $('run-note').textContent = 'From the "machine running" input of each reader. "Switched off" means the machine had no power (the reader went silent).'
    + (devs.some(isMotorSignal) ? ` On washers ${MOTOR_SIGNAL_WASHERS.join(', ')} the signal is the motor: under ${MOTOR_MIN_RUN_MIN} minutes is loading or unloading and counts as stopped.` : '');
}

function pickDay(key) {
  if (!key) return;
  state.day = key > todayKey() ? todayKey() : key;
  loadDay();
}

// ---------------------------------------------------------------------------
// Load
// ---------------------------------------------------------------------------
// week: false when only the chart selection changed (the week close is for every meter).
async function load({ force = false, week = true } = {}) {
  if (!api.isConfigured()) {
    notice('This page is not connected yet. Put the Supabase publishable key in <code>docs/assets/config.js</code>.');
    return;
  }
  if (!auth.isSignedIn()) { showAuth(); return; }
  try {
    state.devices = await api.listDevices();
    fillSelect();
    const ids = selectedDevices().map((d) => d.id);
    const allIds = state.devices.map((d) => d.id);
    const mon = thisMonday();
    const [totals, weekRows, daily, recent, runNow] = await Promise.all([
      api.latestTotals(allIds),
      api.dailyUsage({ fromDay: mon, ids: allIds }),
      ids.length ? api.dailyUsage({ fromDay: addDays(mon, -7 * (WEEKS_SHOWN - 1)), ids }) : [],
      ids.length ? api.channelUsage({ ids, limit: 300 }) : [],
      loadRunNow(state.devices).catch(() => new Map()),  // empty until the machine-running SQL is run
    ]);
    state.runNow = runNow;
    const channels = sortChannels(new Set(totals.filter((t) => ids.includes(t.device_id)).map((t) => t.channel)));
    const range = periodRange(state.period);
    renderDevices(totals, weekRows);
    state.channels = channels;
    renderDaily(dailySeries(daily, range.from, range.to, channels), channels, range);
    renderWeekly(daily, channels);
    renderRecent(recent);
    loadDay();
    if (week) { loadWeek({ force }); loadUsage(); }
    notice('');
    $('updated').textContent = dtFmt.format(new Date());
  } catch (err) {
    console.error(err);
    if (!auth.isSignedIn()) { showAuth('Your session ended. Please sign in again.'); return; }
    notice(`Could not load the readings (${esc(err.message)}). Check the key in <code>config.js</code> and that the SQL setup was run.`);
  }
}

// CSV in "long" format (one row per meter input), easy to pivot in Excel.
async function exportCsv() {
  const btn = $('export');
  btn.disabled = true;
  try {
    const devices = new Map(state.devices.map((d) => [d.id, d]));
    const since = new Date(`${addDays(periodRange(state.period).from, -1)}T23:00:00Z`).toISOString();  // covers Irish midnight in summer and winter
    const ids = selectedDevices().map((d) => d.id);
    const rows = [];
    for (let offset = 0; ; offset += 1000) {
      const page = await api.channelUsage({ ids, since, limit: 1000, offset });
      rows.push(...page);
      if (page.length < 1000) break;
    }
    const cell = (v) => (v == null ? '' : /[",\n]/.test(String(v)) ? `"${String(v).replace(/"/g, '""')}"` : String(v));
    const local = new Intl.DateTimeFormat('sv-SE', { timeZone: TIME_ZONE, dateStyle: 'short', timeStyle: 'medium' });
    const lines = rows.reverse().map((r) => {
      const d = devices.get(r.device_id) || {};
      return [local.format(new Date(r.created_at)), d.name, d.kind, r.channel, r.litres, r.pulses, r.used_l].map(cell).join(',');
    });
    const csv = ['time,meter,kind,channel,total_l,counter_pulses,used_l', ...lines].join('\n');
    const a = document.createElement('a');
    a.href = URL.createObjectURL(new Blob([csv], { type: 'text/csv' }));
    a.download = `water-readings-${dayKey(new Date())}.csv`;
    a.click();
    URL.revokeObjectURL(a.href);
  } catch (err) {
    notice(`Download failed (${esc(err.message)}).`);
  } finally {
    btn.disabled = false;
  }
}

// ---------------------------------------------------------------------------
// Events
// ---------------------------------------------------------------------------
$('machine').addEventListener('change', (e) => { state.selection = e.target.value; load({ week: false }); });
$('refresh').addEventListener('click', () => load({ force: true }));
$('export').addEventListener('click', exportCsv);
document.querySelectorAll('[data-period]').forEach((b) => b.addEventListener('click', () => {
  document.querySelectorAll('[data-period]').forEach((x) => x.setAttribute('aria-pressed', String(x === b)));
  state.period = b.dataset.period;
  load({ week: false });
}));
const showUnit = () => document.querySelectorAll('[data-unit]').forEach((x) => x.setAttribute('aria-pressed', String(x.dataset.unit === state.unit)));
showUnit();
document.querySelectorAll('[data-unit]').forEach((b) => b.addEventListener('click', () => {
  state.unit = b.dataset.unit;
  localStorage.setItem(UNIT_KEY, state.unit);
  showUnit();
  if (state.dailyArgs) renderDaily(...state.dailyArgs);
  if (state.dayData) renderDay();
}));
$('toggle-table').addEventListener('click', (e) => {
  const showTable = $('daily-table').hidden;
  $('daily-table').hidden = !showTable;
  $('chart').hidden = showTable;
  if (!showTable && state.chartArgs) renderStackedBars($('chart'), state.chartArgs);  // it has no width while hidden
  e.target.textContent = showTable ? 'Show as chart' : 'Show as table';
});
$('day').addEventListener('change', (e) => pickDay(e.target.value));
$('day-prev').addEventListener('click', () => pickDay(addDays(state.day || todayKey(), -1)));
$('day-next').addEventListener('click', () => pickDay(addDays(state.day || todayKey(), 1)));
$('toggle-day-table').addEventListener('click', (e) => {
  const showTable = $('day-table').hidden;
  $('day-table').hidden = !showTable;
  $('day-chart').hidden = showTable;
  if (!showTable && state.dayArgs) renderDayLines($('day-chart'), state.dayArgs);
  e.target.textContent = showTable ? 'Show as chart' : 'Show as table';
});
let resizeTimer;
window.addEventListener('resize', () => {
  clearTimeout(resizeTimer);
  resizeTimer = setTimeout(() => {
    if (state.chartArgs) renderStackedBars($('chart'), state.chartArgs);
    if (state.dayArgs) renderDayLines($('day-chart'), state.dayArgs);
  }, 200);
});

// ---------------------------------------------------------------------------
// Login
// ---------------------------------------------------------------------------
function authMsg(id, text, ok = false) {
  $(id).hidden = !text;
  $(id).textContent = text || '';
  $(id).classList.toggle('ok', ok);
}

function showApp() {
  $('auth').hidden = true;
  $('app').hidden = false;
  $('app-footer').hidden = false;
  $('user-bar').hidden = false;
  $('user-email').textContent = auth.email();
}

function showAuth(message, passwordStep = false) {
  $('app').hidden = true;
  $('app-footer').hidden = true;
  $('user-bar').hidden = !passwordStep;
  $('auth').hidden = false;
  $('login-form').hidden = passwordStep;
  $('password-form').hidden = !passwordStep;
  if (passwordStep) {
    $('pw-email').textContent = auth.email() || 'your e-mail';
    authMsg('pw-msg', message);
    $('new-password').focus();
  } else {
    authMsg('login-msg', message);
    $('login-email').focus();
  }
}

$('login-form').addEventListener('submit', async (e) => {
  e.preventDefault();
  const btn = e.submitter || $('login-form').querySelector('button[type=submit]');
  btn.disabled = true;
  authMsg('login-msg', '');
  try {
    await auth.signIn($('login-email').value.trim(), $('login-password').value);
    $('login-password').value = '';
    showApp();
    load();
  } catch (err) {
    authMsg('login-msg', err.status === 400 ? 'Wrong e-mail or password.' : `Could not sign in (${err.message}).`);
  } finally {
    btn.disabled = false;
  }
});

$('forgot').addEventListener('click', async () => {
  const email = $('login-email').value.trim();
  if (!email) { authMsg('login-msg', 'Type your e-mail above first, then click "Forgot password?" again.'); return; }
  try {
    await auth.sendReset(email);
    authMsg('login-msg', 'If that e-mail has an account, a link to choose a new password is on its way.', true);
  } catch (err) {
    authMsg('login-msg', `Could not send the e-mail (${err.message}).`);
  }
});

$('password-form').addEventListener('submit', async (e) => {
  e.preventDefault();
  const pw = $('new-password').value;
  if (pw !== $('new-password-2').value) { authMsg('pw-msg', 'The two passwords are different.'); return; }
  const btn = $('password-form').querySelector('button[type=submit]');
  btn.disabled = true;
  try {
    await auth.setPassword(pw);
    $('new-password').value = $('new-password-2').value = '';
    showApp();
    load();
  } catch (err) {
    authMsg('pw-msg', `Could not save the password (${err.message}).`);
  } finally {
    btn.disabled = false;
  }
});

$('sign-out').addEventListener('click', async () => {
  await auth.signOut();
});

// Signed out anywhere (button, expired session): hide the data straight away.
auth.onChange((s) => {
  if (!s) {
    state.devices = [];
    clearWeek();
    clearUsage();
    ['devices', 'chart', 'daily-table', 'day-chart', 'day-table', 'weekly', 'recent'].forEach((id) => { $(id).innerHTML = ''; });
    showAuth();
  }
});

// Start: an invite or password-reset link first asks for a new password.
const link = auth.takeLinkSession();
if (link?.error) showAuth(`That link did not work (${link.error}). Ask for a new one or use "Forgot password?".`);
else if (link && (link.type === 'invite' || link.type === 'recovery')) showAuth('', true);
else if (auth.isSignedIn()) { showApp(); load(); }
else showAuth();

setInterval(() => { if (auth.isSignedIn() && !$('app').hidden) load(); }, 5 * 60 * 1000);

