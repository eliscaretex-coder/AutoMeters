-- =============================================================================
--  Save space: a reading that repeats the previous one is not stored again.
--
--  The meters send every few minutes, day and night. When nothing changed
--  (night, weekend, machine stopped), each send used to add a new row to
--  readings and one row per inlet to reading_channels, with the same totals.
--
--  Now submit_reading compares the send with the device's latest reading:
--  - Same totals on every inlet (and same power-up): the latest reading is
--    only extended: last_at = now, sends + 1. No new rows.
--  - Anything changed: a new reading, as before.
--  So a row means "these totals, from created_at until last_at".
--
--  Nothing is lost: the litres used per reading, per hour, per day and per
--  week are the same, because the rows that are no longer stored all had
--  0 L used. Machine start / stop events are stored exactly as before.
--
--  Also: readings.payload no longer repeats what is already in the columns
--  and in reading_channels (channels, run events, MAC, name, firmware...).
--  It keeps only the extra details (board, power mode, link...), on the first
--  reading after each power-up, and the battery voltage on every reading.
--
--  channel_usage gets a new column, since_at: the last time the previous
--  totals were confirmed. The water was used between since_at and created_at.
--  The web page uses it to draw the day chart flat while nothing changed.
--
--  Run once in the Supabase SQL Editor (after the earlier files). Safe to run
--  again. It does not change the rows already stored; to shrink them too, run
--  20261201000001_compact_old_readings.sql afterwards (optional).
-- =============================================================================

alter table public.readings add column if not exists last_at timestamptz;          -- last send with the same totals (null = only one)
alter table public.readings add column if not exists sends integer not null default 1;  -- sends merged into this row
comment on column public.readings.last_at is 'Last send that repeated these totals (null = only one send). The row covers created_at..last_at.';
comment on column public.readings.sends is 'Number of sends merged into this row.';

-- Leave room in each page so that extending a reading is a cheap in-place update.
alter table public.readings set (fillfactor = 90);

-- Not used by the page or the devices (they always filter by device): saves space.
drop index if exists public.readings_time_idx;

-- ---------------------------------------------------------------------------
-- channel_usage: same as before, plus since_at. The "plausible usage" check
-- (an adjustment is not usage) measures the time from since_at, i.e. from the
-- last send, not from the first send of the previous totals.
-- ---------------------------------------------------------------------------
create or replace view public.channel_usage
with (security_invoker = true) as
select
  d.reading_id, d.created_at, d.device_id, d.channel, d.litres, d.pulses,
  case
    when d.diff >= 0
     and (d.diff <= 100
          or d.diff <= 100 * greatest(extract(epoch from d.created_at - d.prev_at) / 60.0, 1))
    then d.diff
  end as used_l,
  d.prev_at as since_at
from (
  select c.*,
         c.litres - lag(c.litres) over w                         as diff,
         lag(coalesce(r.last_at, c.created_at)) over w            as prev_at
  from public.reading_channels c
  join public.readings r on r.id = c.reading_id
  window w as (partition by c.device_id, c.channel order by c.created_at, c.reading_id)
) d;

grant select on public.channel_usage to anon, authenticated;

-- ---------------------------------------------------------------------------
-- submit_reading: as before, but a repeat only extends the latest reading
-- ---------------------------------------------------------------------------
create or replace function public.submit_reading(payload jsonb)
returns jsonb
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_token_id   bigint;
  v_mac        text;
  v_name       text;
  v_kind       text;
  v_device_id  bigint;
  v_reading_id bigint;
  v_now        timestamptz := now();
  v_ev         jsonb;
  v_ago        bigint;
  v_report     text := payload ->> 'report';
  v_boot       bigint;
  v_up_at      timestamptz;
  v_last       timestamptz;
  v_prev_id    bigint;
  v_prev_boot  bigint;
  v_channels   jsonb;
  v_power_up   boolean;
begin
  if payload is null or jsonb_typeof(payload) <> 'object' or pg_column_size(payload) > 16384 then
    return jsonb_build_object('ok', false, 'error', 'payload');
  end if;

  select t.id into v_token_id
  from private.ingest_tokens t
  where t.token_hash = encode(extensions.digest(coalesce(payload ->> 'token', ''), 'sha256'), 'hex')
    and not t.revoked;
  if v_token_id is null then
    return jsonb_build_object('ok', false, 'error', 'token');
  end if;

  v_mac  := left(coalesce(nullif(trim(payload ->> 'device'), ''), 'unknown'), 32);
  v_name := left(coalesce(nullif(trim(payload ->> 'machine'), ''), 'unnamed'), 40);
  v_boot := (payload ->> 'boot')::bigint;

  -- The Atom reports a silent reader as switched off: only the event, no reading
  if v_report = 'power_off' then
    select d.id into v_device_id from public.devices d where d.mac = v_mac;
    if v_device_id is null then
      return jsonb_build_object('ok', false, 'error', 'device');
    end if;
    for v_ev in select * from jsonb_array_elements(coalesce(payload -> 'run' -> 'events', '[]'::jsonb)) limit 4 loop
      v_ago := least(greatest(coalesce((v_ev ->> 'ago_s')::bigint, 0), 0), 30 * 86400);
      insert into public.machine_events (device_id, at, active, power_off, boot_id, ev_n, received_at)
      values (v_device_id, v_now - make_interval(secs => v_ago), false, true, v_boot, (v_ev ->> 'n')::int, v_now)
      on conflict (device_id, boot_id, ev_n) do nothing;
    end loop;
    update private.ingest_tokens set last_used = v_now where id = v_token_id;
    return jsonb_build_object('ok', true);
  elsif v_report is not null then
    return jsonb_build_object('ok', false, 'error', 'payload');
  end if;
  v_kind := lower(coalesce(payload ->> 'kind', ''));
  if v_kind not in ('washer', 'boiler', 'canteen', 'other') then v_kind := null; end if;

  -- The kind sent by the device is only used when the device is first seen,
  -- so a kind set by hand in the table is kept.
  insert into public.devices as d (mac, name, kind, fw, rssi, last_seen)
  values (v_mac, v_name, coalesce(v_kind, 'washer'), left(payload ->> 'fw', 20), (payload ->> 'rssi')::smallint, v_now)
  on conflict (mac) do update
    set name = excluded.name, fw = excluded.fw, rssi = excluded.rssi, last_seen = excluded.last_seen
  returning d.id into v_device_id;

  -- The inlets in this send, as stored (first 16 entries, enabled ones, first of a repeated name)
  select coalesce(jsonb_agg(jsonb_build_object('channel', s.channel, 'litres', s.litres, 'pulses', s.pulses) order by s.channel), '[]'::jsonb)
  into v_channels
  from (
    select distinct on (x.channel) x.channel, x.litres, x.pulses
    from (
      select left(coalesce(nullif(trim(e ->> 'name'), ''), 'Water'), 20) as channel,
             round((e ->> 'litres')::numeric, 3) as litres,
             round((e ->> 'pulses')::numeric)::bigint as pulses,
             o
      from jsonb_array_elements(case when jsonb_typeof(payload -> 'channels') = 'array'
                                     then payload -> 'channels' else '[]'::jsonb end) with ordinality as a(e, o)
      where o <= 16 and coalesce((e ->> 'enabled')::boolean, true)
    ) x
    order by x.channel, x.o
  ) s;

  -- A power-up always starts a new reading (it marks where the reader was switched on)
  v_power_up := jsonb_typeof(payload -> 'run' -> 'events') = 'array' and exists (
    select 1 from jsonb_array_elements(payload -> 'run' -> 'events') e
    where coalesce((e ->> 'power_up')::boolean, false));

  select r.id, r.boot_id into v_prev_id, v_prev_boot
  from public.readings r
  where r.device_id = v_device_id
  order by r.created_at desc, r.id desc
  limit 1;

  if v_prev_id is not null
     and not v_power_up
     and v_prev_boot is not distinct from v_boot
     and v_channels = (
       select coalesce(jsonb_agg(jsonb_build_object('channel', c.channel, 'litres', c.litres, 'pulses', c.pulses) order by c.channel), '[]'::jsonb)
       from public.reading_channels c where c.reading_id = v_prev_id)
  then
    -- Same totals as the latest reading: extend it
    update public.readings
       set last_at = v_now, sends = sends + 1,
           seq = (submit_reading.payload ->> 'seq')::int,
           uptime_s = (submit_reading.payload ->> 'uptime_s')::bigint,
           rssi = (submit_reading.payload ->> 'rssi')::smallint
     where id = v_prev_id;
    v_reading_id := v_prev_id;
  else
    insert into public.readings (created_at, device_id, rssi, fw, boot_id, seq, uptime_s, payload)
    values (v_now, v_device_id, (payload ->> 'rssi')::smallint, left(payload ->> 'fw', 20),
            v_boot, (payload ->> 'seq')::int, (payload ->> 'uptime_s')::bigint,
            -- Only the extra details (the rest is in the columns, reading_channels and
            -- machine_events), and only once per power-up: they do not change in between.
            -- The battery voltage is kept on every reading.
            case when v_prev_id is null or v_prev_boot is distinct from v_boot
                 then payload - array['token', 'channels', 'run', 'device', 'machine', 'fw', 'boot', 'seq', 'uptime_s', 'rssi', 'wakes']
                 else jsonb_strip_nulls(jsonb_build_object('battery_v', payload -> 'battery_v'))
            end)
    returning id into v_reading_id;

    insert into public.reading_channels (reading_id, device_id, created_at, channel, litres, pulses)
    select v_reading_id, v_device_id, v_now, c ->> 'channel', (c ->> 'litres')::numeric, (c ->> 'pulses')::bigint
    from jsonb_array_elements(v_channels) c
    on conflict do nothing;
  end if;

  -- Machine running: one row per start / stop (a resend is ignored)
  if jsonb_typeof(payload -> 'run') = 'object' and jsonb_typeof(payload -> 'run' -> 'events') = 'array' then
    for v_ev in select * from jsonb_array_elements(payload -> 'run' -> 'events') limit 32 loop
      continue when v_ev ->> 'on' is null;
      v_ago := least(greatest(coalesce((v_ev ->> 'ago_s')::bigint, 0), 0), 30 * 86400);
      insert into public.machine_events (device_id, at, active, power_up, power_off, boot_id, ev_n, reading_id, received_at)
      values (v_device_id, v_now - make_interval(secs => v_ago), (v_ev ->> 'on')::boolean,
              coalesce((v_ev ->> 'power_up')::boolean, false), coalesce((v_ev ->> 'power_off')::boolean, false),
              v_boot, (v_ev ->> 'n')::int, v_reading_id, v_now)
      on conflict (device_id, boot_id, ev_n) do nothing;
      if coalesce((v_ev ->> 'power_up')::boolean, false) then
        v_up_at := v_now - make_interval(secs => v_ago);
      end if;
    end loop;

    -- The reader was just switched on and nobody reported it off (Atom restarted
    -- meanwhile): it was off since the last send of its previous power-up.
    if v_up_at is not null then
      select max(least(coalesce(r.last_at, r.created_at), v_up_at)) into v_last
      from public.readings r
      where r.device_id = v_device_id and r.id <> v_reading_id
        and r.boot_id is distinct from v_boot and r.created_at < v_up_at;
      if v_last is not null and not exists (
        select 1 from public.machine_events m
        where m.device_id = v_device_id and m.power_off and m.at >= v_last and m.at <= v_up_at
      ) then
        insert into public.machine_events (device_id, at, active, power_off, boot_id, ev_n, reading_id, received_at)
        values (v_device_id, v_last, false, true, v_boot, 0, v_reading_id, v_now)
        on conflict (device_id, boot_id, ev_n) do nothing;
      end if;
    end if;
  end if;

  update private.ingest_tokens set last_used = v_now where id = v_token_id;

  return jsonb_build_object('ok', true);
exception
  when invalid_text_representation or numeric_value_out_of_range then
    return jsonb_build_object('ok', false, 'error', 'payload');
end;
$$;

revoke execute on function public.submit_reading(jsonb) from public;
grant execute on function public.submit_reading(jsonb) to anon, authenticated;
