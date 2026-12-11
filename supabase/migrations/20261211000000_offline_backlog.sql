-- =============================================================================
--  Readings kept while the Internet is down are stored at the right time
--
--  Before: when the Atom lost the Internet, the readers kept counting but
--  nothing reached Supabase. When it came back, the next reading carried the
--  whole total, so all the water used during the outage landed at the moment
--  the Internet returned (e.g. 122,530 L on the Boiler at one instant, and the
--  days in between showed zero).
--
--  From Atom firmware 2.9.0 the Atom keeps the readings in its flash while it
--  is offline (they survive a restart) and sends them in order when the
--  Internet is back. Each reading now carries "at": the time (Unix seconds,
--  from the Atom's Internet clock) when the Atom received it. This file makes
--  Supabase use that time:
--
--  - submit_reading: "at" (when present and sensible: not more than 35 days
--    old, not in the future) becomes the reading's time (created_at / last_at)
--    and the base for the machine start / stop times ("ago_s" counts back
--    from "at"). Without "at" (older firmware) nothing changes: the time of
--    arrival is used, as before.
--  - submit_readings: the same, for up to 50 readings in one call, so the
--    Atom can send a long backlog quickly.
--  - gateways: the Atom says "still here" every 10 min (payload
--    "report": "heartbeat"), with how many readings it is still holding. The
--    e-mail alert (20261211000001_silence_alert.sql) uses it.
--  - devices.last_seen is the time of the newest reading received (no longer
--    pulled back by an old reading arriving late).
--
--  Run once in the Supabase SQL Editor, BEFORE updating the Atom to 2.9.0
--  (after the earlier files). Safe to run again.
-- =============================================================================

-- ---------------------------------------------------------------------------
-- machine_events (start / stop of the machines): created here too, empty, when
-- 20261127000000_machine_running.sql was never run, because submit_reading and
-- the alert use it. Running that file later still works (same table).
-- ---------------------------------------------------------------------------
create table if not exists public.machine_events (
  id           bigint generated always as identity primary key,
  device_id    bigint not null references public.devices (id) on delete cascade,
  at           timestamptz not null,
  active       boolean not null,
  power_up     boolean not null default false,
  power_off    boolean not null default false,
  boot_id      bigint,
  ev_n         integer,
  reading_id   bigint references public.readings (id) on delete set null,
  received_at  timestamptz not null default now(),
  unique (device_id, boot_id, ev_n)
);
create index if not exists machine_events_device_time_idx on public.machine_events (device_id, at);
alter table public.machine_events enable row level security;
revoke all on public.machine_events from anon;
revoke insert, update, delete, truncate on public.machine_events from authenticated;
grant select on public.machine_events to authenticated;
drop policy if exists "members read machine events" on public.machine_events;
create policy "members read machine events" on public.machine_events
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);

-- ---------------------------------------------------------------------------
-- Gateways (the Atoms): last time each one was heard
-- ---------------------------------------------------------------------------
create table if not exists public.gateways (
  mac        text primary key,
  name       text,
  fw         text,
  ip         text,
  backlog    integer not null default 0,   -- readings still waiting in the Atom's flash
  last_seen  timestamptz not null default now(),
  created_at timestamptz not null default now()
);
comment on table public.gateways is 'Atoms (ESP-NOW gateways): last heartbeat and readings still waiting to be sent.';

alter table public.gateways enable row level security;
revoke all on public.gateways from anon;
revoke insert, update, delete, truncate on public.gateways from authenticated;
grant select on public.gateways to authenticated;
drop policy if exists "members read gateways" on public.gateways;
create policy "members read gateways" on public.gateways
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);

-- ---------------------------------------------------------------------------
-- submit_reading: as before, plus "at" (the time of the reading) and heartbeats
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
  v_at         timestamptz;   -- when the reading was taken (= v_now unless the Atom says otherwise)
  v_at_s       numeric;
  v_ev         jsonb;
  v_ago        bigint;
  v_report     text := payload ->> 'report';
  v_boot       bigint;
  v_up_at      timestamptz;
  v_last       timestamptz;
  v_prev_id    bigint;
  v_prev_boot  bigint;
  v_prev_at    timestamptz;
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

  -- Time of the reading: the Atom's clock, if it is sensible
  v_at := v_now;
  if jsonb_typeof(payload -> 'at') = 'number' then
    v_at_s := (payload ->> 'at')::numeric;
    if v_at_s > extract(epoch from v_now - interval '35 days') then
      v_at := least(to_timestamp(v_at_s::double precision), v_now);
    end if;
  end if;

  v_mac  := left(coalesce(nullif(trim(payload ->> 'device'), ''), 'unknown'), 32);
  v_name := left(coalesce(nullif(trim(payload ->> 'machine'), ''), 'unnamed'), 40);
  v_boot := (payload ->> 'boot')::bigint;

  -- The Atom says "still here" (no reading)
  if v_report = 'heartbeat' then
    insert into public.gateways as g (mac, name, fw, ip, backlog, last_seen)
    values (v_mac, v_name, left(payload ->> 'fw', 20), left(payload ->> 'ip', 40),
            greatest(coalesce((payload ->> 'backlog')::int, 0), 0), v_now)
    on conflict (mac) do update
      set name = excluded.name, fw = excluded.fw, ip = excluded.ip,
          backlog = excluded.backlog, last_seen = excluded.last_seen;
    update private.ingest_tokens set last_used = v_now where id = v_token_id;
    return jsonb_build_object('ok', true);
  end if;

  -- The Atom reports a silent reader as switched off: only the event, no reading
  if v_report = 'power_off' then
    select d.id into v_device_id from public.devices d where d.mac = v_mac;
    if v_device_id is null then
      return jsonb_build_object('ok', false, 'error', 'device');
    end if;
    for v_ev in select * from jsonb_array_elements(coalesce(payload -> 'run' -> 'events', '[]'::jsonb)) limit 4 loop
      v_ago := least(greatest(coalesce((v_ev ->> 'ago_s')::bigint, 0), 0), 30 * 86400);
      insert into public.machine_events (device_id, at, active, power_off, boot_id, ev_n, received_at)
      values (v_device_id, v_at - make_interval(secs => v_ago), false, true, v_boot, (v_ev ->> 'n')::int, v_now)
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
  -- so a kind set by hand in the table is kept. A late (backlog) reading does
  -- not overwrite newer details.
  insert into public.devices as d (mac, name, kind, fw, rssi, last_seen)
  values (v_mac, v_name, coalesce(v_kind, 'washer'), left(payload ->> 'fw', 20), (payload ->> 'rssi')::smallint, v_at)
  on conflict (mac) do update
    set name      = case when d.last_seen is null or excluded.last_seen >= d.last_seen then excluded.name else d.name end,
        fw        = case when d.last_seen is null or excluded.last_seen >= d.last_seen then excluded.fw else d.fw end,
        rssi      = case when d.last_seen is null or excluded.last_seen >= d.last_seen then excluded.rssi else d.rssi end,
        last_seen = greatest(d.last_seen, excluded.last_seen)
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

  select r.id, r.boot_id, r.created_at into v_prev_id, v_prev_boot, v_prev_at
  from public.readings r
  where r.device_id = v_device_id
  order by r.created_at desc, r.id desc
  limit 1;

  if v_prev_id is not null
     and not v_power_up
     and v_at >= v_prev_at                       -- not an older reading arriving late
     and v_prev_boot is not distinct from v_boot
     and v_channels = (
       select coalesce(jsonb_agg(jsonb_build_object('channel', c.channel, 'litres', c.litres, 'pulses', c.pulses) order by c.channel), '[]'::jsonb)
       from public.reading_channels c where c.reading_id = v_prev_id)
  then
    -- Same totals as the latest reading: extend it (a resend of the same reading changes nothing)
    update public.readings
       set last_at = greatest(coalesce(last_at, created_at), v_at),
           sends = sends + 1,
           seq = (submit_reading.payload ->> 'seq')::int,
           uptime_s = (submit_reading.payload ->> 'uptime_s')::bigint,
           rssi = (submit_reading.payload ->> 'rssi')::smallint
     where id = v_prev_id;
    v_reading_id := v_prev_id;
  else
    insert into public.readings (created_at, device_id, rssi, fw, boot_id, seq, uptime_s, payload)
    values (v_at, v_device_id, (payload ->> 'rssi')::smallint, left(payload ->> 'fw', 20),
            v_boot, (payload ->> 'seq')::int, (payload ->> 'uptime_s')::bigint,
            -- Only the extra details (the rest is in the columns, reading_channels and
            -- machine_events), and only once per power-up: they do not change in between.
            -- The battery voltage is kept on every reading; "late" marks a reading
            -- that waited in the Atom (received_at = when it reached Supabase).
            case when v_prev_id is null or v_prev_boot is distinct from v_boot
                 then payload - array['token', 'channels', 'run', 'device', 'machine', 'fw', 'boot', 'seq', 'uptime_s', 'rssi', 'wakes', 'at']
                 else jsonb_strip_nulls(jsonb_build_object('battery_v', payload -> 'battery_v'))
            end
            || case when v_now - v_at > interval '5 minutes'
                    then jsonb_build_object('received_at', v_now) else '{}'::jsonb end)
    returning id into v_reading_id;

    insert into public.reading_channels (reading_id, device_id, created_at, channel, litres, pulses)
    select v_reading_id, v_device_id, v_at, c ->> 'channel', (c ->> 'litres')::numeric, (c ->> 'pulses')::bigint
    from jsonb_array_elements(v_channels) c
    on conflict do nothing;
  end if;

  -- Machine running: one row per start / stop (a resend is ignored)
  if jsonb_typeof(payload -> 'run') = 'object' and jsonb_typeof(payload -> 'run' -> 'events') = 'array' then
    for v_ev in select * from jsonb_array_elements(payload -> 'run' -> 'events') limit 32 loop
      continue when v_ev ->> 'on' is null;
      v_ago := least(greatest(coalesce((v_ev ->> 'ago_s')::bigint, 0), 0), 30 * 86400);
      insert into public.machine_events (device_id, at, active, power_up, power_off, boot_id, ev_n, reading_id, received_at)
      values (v_device_id, v_at - make_interval(secs => v_ago), (v_ev ->> 'on')::boolean,
              coalesce((v_ev ->> 'power_up')::boolean, false), coalesce((v_ev ->> 'power_off')::boolean, false),
              v_boot, (v_ev ->> 'n')::int, v_reading_id, v_now)
      on conflict (device_id, boot_id, ev_n) do nothing;
      if coalesce((v_ev ->> 'power_up')::boolean, false) then
        v_up_at := v_at - make_interval(secs => v_ago);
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

-- ---------------------------------------------------------------------------
-- submit_readings: several readings in one call (the Atom's backlog)
--   POST /rest/v1/rpc/submit_readings
--   body: {"payload": {"token": "...", "items": [{...reading...}, ...]}}
-- Each item is one submit_reading payload (without the token), in time order.
-- A reading that is refused (bad data, unknown reader) is skipped, so one bad
-- reading can never block the ones after it. Answer: {"ok": true, "done": n,
-- "skipped": k}; a wrong token refuses the whole call.
-- ---------------------------------------------------------------------------
create or replace function public.submit_readings(payload jsonb)
returns jsonb
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_token   text := payload ->> 'token';
  v_item    jsonb;
  v_res     jsonb;
  v_done    integer := 0;
  v_skipped integer := 0;
begin
  if payload is null or jsonb_typeof(payload) <> 'object' or jsonb_typeof(payload -> 'items') <> 'array'
     or jsonb_array_length(payload -> 'items') > 50 then
    return jsonb_build_object('ok', false, 'error', 'payload');
  end if;
  if not exists (
    select 1 from private.ingest_tokens t
    where t.token_hash = encode(extensions.digest(coalesce(v_token, ''), 'sha256'), 'hex') and not t.revoked
  ) then
    return jsonb_build_object('ok', false, 'error', 'token');
  end if;

  for v_item in select e from jsonb_array_elements(payload -> 'items') as a(e) loop
    begin
      if jsonb_typeof(v_item) <> 'object' then
        v_res := jsonb_build_object('ok', false);
      else
        v_res := public.submit_reading(v_item || jsonb_build_object('token', v_token));
      end if;
    exception when others then
      v_res := jsonb_build_object('ok', false);
    end;
    if coalesce((v_res ->> 'ok')::boolean, false) then v_done := v_done + 1; else v_skipped := v_skipped + 1; end if;
  end loop;

  return jsonb_build_object('ok', true, 'done', v_done, 'skipped', v_skipped);
end;
$$;

revoke execute on function public.submit_readings(jsonb) from public;
grant execute on function public.submit_readings(jsonb) to anon, authenticated;
