-- =============================================================================
--  AutoMeters: the readings can only be read by people who are logged in
--
--  Run once in the Supabase SQL Editor (after the earlier files). Safe to run again.
--
--  Before: anyone with the publishable key (it is inside the public web page)
--  could read every reading. After:
--  - Reading the data (tables and the views on them) needs a logged-in user
--    (Supabase Auth). Anonymous sign-ins are refused too.
--  - The meters still send readings exactly as before: submit_reading() checks
--    their ingest token and stays open to the publishable key. Nothing changes
--    on the XIAO readers.
--  - The Atom shows "this week" totals on its screen. It used to read them like
--    the web page did; from firmware 2026-12-05 it asks device_week() below,
--    which checks the same ingest token. An Atom with older firmware keeps
--    sending readings but its week totals stop updating until it is updated.
--
--  IMPORTANT: also turn off public sign-up, so nobody can create an account:
--  Authentication > Sign In / Providers > "Allow new users to sign up" = off.
-- =============================================================================

-- ---------------------------------------------------------------------------
-- 1. Read policies: logged-in users only
-- ---------------------------------------------------------------------------
-- "Member" = logged in with a real account (not an anonymous sign-in):
--   (select auth.uid()) is not null and is_anonymous is not true

drop policy if exists "devices are readable" on public.devices;
drop policy if exists "readings are readable" on public.readings;
drop policy if exists "reading channels are readable" on public.reading_channels;
drop policy if exists "machine events are readable" on public.machine_events;

drop policy if exists "members read devices" on public.devices;
drop policy if exists "members read readings" on public.readings;
drop policy if exists "members read reading channels" on public.reading_channels;
drop policy if exists "members read machine events" on public.machine_events;

create policy "members read devices" on public.devices
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);
create policy "members read readings" on public.readings
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);
create policy "members read reading channels" on public.reading_channels
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);
create policy "members read machine events" on public.machine_events
  for select to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);

-- No direct reads with the publishable key alone. (The views use
-- security_invoker, so even if a later file grants them to anon again, the
-- policies above still return nothing to anon.)
revoke select on public.devices, public.readings, public.reading_channels, public.machine_events from anon;
revoke select on public.channel_usage, public.daily_usage, public.latest_totals, public.machine_periods from anon;
grant select on public.devices, public.readings, public.reading_channels, public.machine_events to authenticated;
grant select on public.channel_usage, public.daily_usage, public.latest_totals, public.machine_periods to authenticated;

-- ---------------------------------------------------------------------------
-- 2. device_week: what the Atom needs for its "this week" screen
-- ---------------------------------------------------------------------------
-- Per meter (MAC) and input: litres used from p_from (a Monday, Irish date)
-- until now, and the latest pulse count. Needs a valid ingest token.
create or replace function public.device_week(p_token text, p_from date)
returns table (mac text, channel text, used_l numeric, pulses bigint)
language plpgsql
stable
security definer
set search_path = ''
as $$
begin
  if not exists (
    select 1 from private.ingest_tokens t
    where t.token_hash = encode(extensions.digest(coalesce(p_token, ''), 'sha256'), 'hex')
      and not t.revoked
  ) then
    raise exception 'invalid ingest token' using errcode = '28000';
  end if;

  return query
  with week as (
    select u.device_id, u.channel, sum(u.used_l) as used_l
    from public.daily_usage u
    where u.day >= p_from
    group by 1, 2
  )
  select d.mac, coalesce(w.channel, l.channel), coalesce(w.used_l, 0)::numeric, l.pulses
  from week w
  full join public.latest_totals l on l.device_id = w.device_id and l.channel = w.channel
  join public.devices d on d.id = coalesce(w.device_id, l.device_id);
end;
$$;

revoke execute on function public.device_week(text, date) from public;
grant execute on function public.device_week(text, date) to anon, authenticated;
