-- =============================================================================
--  E-mail alert: a meter or the Atom has sent nothing for more than 1 hour
--
--  Every 10 minutes (pg_cron) Supabase checks:
--  - each reader (table devices): its newest reading is older than 1 hour.
--    Not counted: a reader whose machine is switched off (the Atom reported
--    it as "off": mains readers go off with their machine), and readers with
--    devices.silence_alert = false (e.g. one taken out of service).
--  - each Atom (table gateways, firmware 2.9.0 or later): no "still here"
--    for more than 1 hour (Internet down, Atom without power...).
--  When something goes silent you get ONE e-mail listing what is silent;
--  when it comes back you get one "back online" e-mail. No repeats in between.
--
--  The e-mail goes out from your own Gmail: a small Google Apps Script web app
--  (supabase/alert_mailer/Code.gs) sends it with MailApp, and the database
--  calls it with pg_net. Its address and secret key are kept in Supabase Vault
--  (encrypted), never in this file. The script only mails the address written
--  in it, so a leaked key cannot be used to mail anyone else.
--
--  Run once in the Supabase SQL Editor (after 20261211000000_offline_backlog.sql).
--  Safe to run again. Then set the address and the key (see the end of the file).
-- =============================================================================

create extension if not exists pg_cron with schema pg_catalog;
create extension if not exists pg_net with schema extensions;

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
-- Gateways (the Atoms): last time each one was heard (also in
-- 20261211000000_offline_backlog.sql; created here if that file has not run yet)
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

-- Readers can be left out of the alert (true = watched)
alter table public.devices add column if not exists silence_alert boolean not null default true;
comment on column public.devices.silence_alert is 'Send an e-mail when this reader is silent for too long (false = never).';

-- ---------------------------------------------------------------------------
-- Settings: who gets the e-mail and after how long
-- ---------------------------------------------------------------------------
create table if not exists private.alert_settings (
  id              integer primary key default 1 check (id = 1),  -- a single row
  email           text not null,
  silence_minutes integer not null default 60 check (silence_minutes >= 15),
  enabled         boolean not null default true
);

-- What is silent right now (and already in an e-mail)
create table if not exists private.silence_alerts (
  kind       text not null,         -- 'reader' or 'atom'
  key        text not null,         -- MAC address
  name       text,
  last_seen  timestamptz,
  alerted_at timestamptz not null default now(),
  primary key (kind, key)
);

-- ---------------------------------------------------------------------------
-- Send one e-mail through the Gmail script. Returns the pg_net request id (null = not sent).
-- The answer can be checked in net._http_response (see the end of the file):
-- Google answers 302 (a redirect to the script's reply) when the script ran.
-- ---------------------------------------------------------------------------
create or replace function private.send_alert_email(p_subject text, p_text text)
returns bigint
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_set private.alert_settings;
  v_url text;
  v_key text;
begin
  select * into v_set from private.alert_settings where id = 1;
  if v_set is null or not v_set.enabled then
    raise notice 'alert e-mail: no address set (private.alert_settings) or turned off';
    return null;
  end if;
  select s.decrypted_secret into v_url from vault.decrypted_secrets s where s.name = 'alert_mailer_url' limit 1;
  select s.decrypted_secret into v_key from vault.decrypted_secrets s where s.name = 'alert_mailer_key' limit 1;
  if coalesce(v_url, '') = '' or coalesce(v_key, '') = '' then
    raise notice 'alert e-mail: alert_mailer_url / alert_mailer_key missing in Vault';
    return null;
  end if;
  return net.http_post(
    url     := v_url,
    headers := jsonb_build_object('Content-Type', 'application/json'),
    body    := jsonb_build_object('key', v_key, 'to', v_set.email, 'subject', p_subject, 'text', p_text),
    timeout_milliseconds := 20000
  );
end;
$$;

-- ---------------------------------------------------------------------------
-- What is silent now: readers and Atoms not heard since p_cutoff
-- ---------------------------------------------------------------------------
create or replace function private.silent_now(p_cutoff timestamptz)
returns table (kind text, key text, name text, last_seen timestamptz)
language sql
stable
security definer
set search_path = ''
as $$
  -- Readers: newest reading older than the limit, machine not switched off
  select 'reader', d.mac, d.name, d.last_seen
  from public.devices d
  where d.silence_alert
    and d.last_seen is not null
    and d.last_seen < p_cutoff
    and coalesce((select m.power_off from public.machine_events m
                  where m.device_id = d.id
                  order by m.at desc, m.id desc limit 1), false) = false
  union all
  -- Atoms: no heartbeat
  select 'atom', g.mac, g.name, g.last_seen
  from public.gateways g
  where g.last_seen < p_cutoff
$$;

-- ---------------------------------------------------------------------------
-- The check (run by pg_cron every 10 min). Returns what it did, for testing.
-- ---------------------------------------------------------------------------
create or replace function private.check_silence()
returns text
language plpgsql
security definer
set search_path = ''
as $$
declare
  v_set     private.alert_settings;
  v_cutoff  timestamptz;
  v_new     text := '';
  v_back    text := '';
  v_n_new   integer := 0;
  v_n_back  integer := 0;
  r         record;
  v_body    text;
begin
  select * into v_set from private.alert_settings where id = 1;
  if v_set is null or not v_set.enabled then
    return 'off: no address set';
  end if;
  if not exists (select 1 from vault.decrypted_secrets s where s.name = 'alert_mailer_url' and coalesce(s.decrypted_secret, '') <> '') then
    return 'off: no alert_mailer_url in Vault';
  end if;
  v_cutoff := now() - make_interval(mins => v_set.silence_minutes);

  -- Newly silent
  for r in select s.* from private.silent_now(v_cutoff) s
           where not exists (select 1 from private.silence_alerts a where a.kind = s.kind and a.key = s.key)
           order by s.kind, s.name loop
    v_n_new := v_n_new + 1;
    v_new := v_new || format(E'- %s %s: last heard %s\n',
                             case r.kind when 'atom' then 'Atom' else 'Reader' end, coalesce(r.name, r.key),
                             to_char(r.last_seen at time zone 'Europe/Dublin', 'Dy DD Mon HH24:MI'));
    insert into private.silence_alerts (kind, key, name, last_seen) values (r.kind, r.key, r.name, r.last_seen);
  end loop;

  -- Back again (a reader only taken out of the alert, or deleted, is just forgotten)
  for r in select a.* from private.silence_alerts a
           where not exists (select 1 from private.silent_now(v_cutoff) s where s.kind = a.kind and s.key = a.key)
           order by a.kind, a.name loop
    delete from private.silence_alerts a where a.kind = r.kind and a.key = r.key;
    continue when not exists (select 1 from public.devices d where r.kind = 'reader' and d.mac = r.key and d.silence_alert and d.last_seen >= v_cutoff)
              and not exists (select 1 from public.gateways g where r.kind = 'atom' and g.mac = r.key and g.last_seen >= v_cutoff);
    v_n_back := v_n_back + 1;
    v_back := v_back || format(E'- %s %s: silent since %s, back now\n',
                               case r.kind when 'atom' then 'Atom' else 'Reader' end, coalesce(r.name, r.key),
                               to_char(r.last_seen at time zone 'Europe/Dublin', 'Dy DD Mon HH24:MI'));
  end loop;

  if v_n_new > 0 then
    v_body := format(E'Nothing received for more than %s minutes from:\n\n%s\n', v_set.silence_minutes, v_new)
           || E'Possible causes: the Atom has no Internet or no power, or a reader has a flat battery / is out of range.\n'
           || E'An Atom with firmware 2.9.0 keeps the readings while offline and sends them when the Internet is back.\n';
    if v_n_back > 0 then v_body := v_body || E'\nBack online:\n\n' || v_back; end if;
    perform private.send_alert_email(
      format('AutoMeters: no data for over %s min from %s', v_set.silence_minutes,
             (select coalesce(a.name, a.key) from private.silence_alerts a
              where a.alerted_at = now() order by a.kind, a.name limit 1)
             || case when v_n_new > 1 then format(' and %s more', v_n_new - 1) else '' end),
      v_body);
  elsif v_n_back > 0 then
    perform private.send_alert_email('AutoMeters: back online', E'Sending again:\n\n' || v_back);
  end if;

  return format('%s newly silent, %s back, %s silent now', v_n_new, v_n_back, (select count(*) from private.silent_now(v_cutoff)));
end;
$$;

revoke all on function private.send_alert_email(text, text) from public;
revoke all on function private.check_silence() from public;
revoke all on function private.silent_now(timestamptz) from public;

-- ---------------------------------------------------------------------------
-- Every 10 minutes
-- ---------------------------------------------------------------------------
select cron.unschedule(jobid) from cron.job where jobname = 'autometers-silence-alert';
select cron.schedule('autometers-silence-alert', '*/10 * * * *', $$select private.check_silence()$$);

-- =============================================================================
--  Then, once (in the SQL Editor, with your own values):
--
--  1. The Gmail script: open https://script.google.com signed in with the Gmail
--     account that will send the alerts > New project > paste
--     supabase/alert_mailer/Code.gs > set TO and SECRET at the top > Deploy >
--     New deployment > type "Web app", Execute as "Me", Who has access "Anyone"
--     > Deploy > allow access > copy the Web app URL (https://script.google.com/macros/s/.../exec).
--
--  2. The address and the script (same SECRET as in the script):
--       insert into private.alert_settings (id, email) values (1, 'you@gmail.com')
--       on conflict (id) do update set email = excluded.email;
--       select vault.create_secret('https://script.google.com/macros/s/.../exec', 'alert_mailer_url');
--       select vault.create_secret('the same SECRET as in the script', 'alert_mailer_key');
--     (to change one later:
--       select vault.update_secret(id, 'new value') from vault.secrets where name = 'alert_mailer_url';)
--
--  3. Test e-mail:
--       select private.send_alert_email('AutoMeters: test', 'If you can read this, the alert works.');
--     and a few seconds later the answer (302 = the script ran; then check the inbox):
--       select status_code, content from net._http_response order by id desc limit 1;
--
--  Optional:
--  - Another limit (minutes):  update private.alert_settings set silence_minutes = 90;
--  - Pause the alerts:         update private.alert_settings set enabled = false;
--  - Leave a reader out:       update public.devices set silence_alert = false where name = '...';
--  - Run the check now:        select private.check_silence();
-- =============================================================================
