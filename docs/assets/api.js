// Small read-only client for the Supabase REST API (PostgREST).
// No library needed: every call is a plain GET with the publishable key plus
// the signed-in person's access token (the data is readable only when logged in).
import { SUPABASE_URL, SUPABASE_KEY } from './config.js';
import * as auth from './auth.js';

export const isConfigured = () => Boolean(SUPABASE_URL && SUPABASE_KEY);

async function headers() {
  return {
    apikey: SUPABASE_KEY,
    Accept: 'application/json',
    Authorization: `Bearer ${await auth.accessToken()}`,
  };
}

async function get(path, params = {}) {
  const url = new URL(`${SUPABASE_URL.replace(/\/+$/, '')}/rest/v1/${path}`);
  for (const [k, v] of Object.entries(params)) {
    if (v !== undefined && v !== null && v !== '') url.searchParams.append(k, v);
  }
  const res = await fetch(url, { headers: await headers() });
  if (!res.ok) {
    let detail = '';
    try { detail = (await res.json()).message || ''; } catch { /* not JSON */ }
    if (res.status === 401) auth.expire();  // token refused: back to the login form
    throw Object.assign(new Error(`Supabase ${res.status}${detail ? `: ${detail}` : ''}`), { status: res.status });
  }
  return res.json();
}

// PostgREST returns at most 1000 rows per request: page through bigger results.
async function getAll(path, params) {
  const rows = [];
  for (let offset = 0; ; offset += 1000) {
    const page = await get(path, { ...params, limit: 1000, offset: offset || undefined });
    rows.push(...page);
    if (page.length < 1000) return rows;
  }
}

const inIds = (ids) => (ids && ids.length ? `in.(${ids.join(',')})` : undefined);

export const listDevices = () =>
  get('devices', { select: '*', order: 'sort_order.asc,name.asc' });

export const latestTotals = (ids) =>
  get('latest_totals', { select: '*', device_id: inIds(ids) });

// Usage per day (Irish time) from fromDay on, oldest first.
export const dailyUsage = ({ fromDay, ids }) =>
  getAll('daily_usage', { select: 'day,device_id,channel,used_l', day: `gte.${fromDay}`, device_id: inIds(ids), order: 'day.asc,device_id.asc,channel.asc' });

export const channelUsage = ({ ids, since, until, limit = 300, offset = 0 }) =>
  get('channel_usage', {
    // '*' so the page also works before the since_at column exists (older SQL)
    select: '*',
    device_id: inIds(ids),
    created_at: since ? `gte.${since}` : undefined,
    and: until ? `(created_at.lt.${until})` : undefined,
    order: 'created_at.desc,reading_id.desc',
    limit,
    offset: offset || undefined,
  });

// Machine running / stopped periods that overlap [since, until) (ISO times).
// ended_at is null while the period is still going.
export const machinePeriods = ({ ids, since, until }) =>
  get('machine_periods', {
    select: 'device_id,state,started_at,ended_at',
    device_id: inIds(ids),
    started_at: `lt.${until}`,
    or: `(ended_at.gt.${since},ended_at.is.null)`,
    order: 'started_at.asc',
    limit: 2000,
  });

// The period each machine is in now (one row per device that has the running input).
export const currentRun = () =>
  get('machine_periods', { select: 'device_id,state,started_at', ended_at: 'is.null' });

// The last periods of one machine, newest first.
export const lastPeriods = ({ deviceId, limit = 100 }) =>
  get('machine_periods', { select: 'device_id,state,started_at,ended_at', device_id: `eq.${deviceId}`, order: 'started_at.desc', limit });

// Every reading per meter input in [since, until) (ISO times), oldest first,
// with the usage since the previous reading (used_l). For the weekly CSV.
export const readingsBetween = ({ ids, since, until }) =>
  getAll('channel_usage', {
    select: 'reading_id,created_at,device_id,channel,litres,pulses,used_l',
    device_id: inIds(ids),
    created_at: `gte.${since}`,
    and: `(created_at.lt.${until})`,
    order: 'created_at.asc,reading_id.asc,channel.asc',
  });

// Every reading per meter input whose time (since_at to created_at) touches
// [since, until), including the first one that arrived after it.
export const readingsCovering = async ({ ids, since, until, dayEnd }) => {
  const params = {
    select: '*',
    device_id: inIds(ids),
    created_at: `gte.${since}`,
    order: 'created_at.asc,reading_id.asc,channel.asc',
  };
  try {
    return await getAll('channel_usage', { ...params, since_at: `lt.${until}` });
  } catch (err) {
    if (err.status !== 400) throw err;
    return getAll('channel_usage', { ...params, and: `(created_at.lt.${dayEnd})` });  // no since_at column yet (older SQL)
  }
};

// The last reading of one meter input before an ISO time (or undefined).
// From the view, so the total includes the adjustment to the physical meter (meter_offsets).
export const lastReadingBefore = async ({ deviceId, channel, before }) =>
  (await get('channel_usage', {
    select: 'created_at,litres,pulses',
    device_id: `eq.${deviceId}`,
    channel: `eq.${channel}`,
    created_at: `lt.${before}`,
    order: 'created_at.desc,reading_id.desc',
    limit: 1,
  }))[0];

// The last reading of one meter input before an ISO time, with the reading it
// belongs to (last_at: the last send that repeated the same totals).
export const readingAt = async ({ deviceId, channel, before }) =>
  (await get('reading_channels', {
    select: 'created_at,litres,pulses,reading:readings(*)',
    device_id: `eq.${deviceId}`,
    channel: `eq.${channel}`,
    created_at: `lt.${before}`,
    order: 'created_at.desc,reading_id.desc',
    limit: 1,
  }))[0];

// Counters typed on the page (the only table the page writes to).
export const sheetValues = ({ from, to }) =>
  getAll('sheet_values', { select: 'monday,row_key,value', monday: `gte.${from}`, and: `(monday.lte.${to})`, order: 'monday.asc,row_key.asc' });

async function write(method, query, body, prefer) {
  const res = await fetch(`${SUPABASE_URL.replace(/\/+$/, '')}/rest/v1/sheet_values?${new URLSearchParams(query)}`, {
    method,
    headers: { ...await headers(), 'Content-Type': 'application/json', Prefer: prefer },
    body: body && JSON.stringify(body),
  });
  if (res.ok) return;
  if (res.status === 401) auth.expire();
  const detail = await res.json().catch(() => null);
  throw Object.assign(new Error(`Supabase ${res.status}${detail?.message ? `: ${detail.message}` : ''}`), { status: res.status });
}
export const saveSheetValue = ({ monday, key, value }) =>
  write('POST', { on_conflict: 'monday,row_key' }, { monday, row_key: key, value, updated_at: new Date().toISOString() }, 'resolution=merge-duplicates,return=minimal');
export const deleteSheetValue = ({ monday, key }) =>
  write('DELETE', { monday: `eq.${monday}`, row_key: `eq.${key}` }, undefined, 'return=minimal');
