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

-- Works whether or not the machine-running file (20261127000000) was run: tables
-- and views that do not exist are skipped. That file is login-only too since
-- 2026-12-07, so running it later no longer opens machine_events to anon.
do $do$
declare
  t   text;
  pol record;
begin
  foreach t in array array['devices', 'readings', 'reading_channels', 'machine_events'] loop
    if to_regclass('public.' || t) is null then
      raise notice 'skipped table %: not created yet', t;
      continue;
    end if;
    -- remove every existing read policy (the old "... are readable" ones included)
    for pol in select policyname from pg_policies
               where schemaname = 'public' and tablename = t and cmd in ('SELECT', 'ALL') loop
      execute format('drop policy %I on public.%I', pol.policyname, t);
    end loop;
    execute format('alter table public.%I enable row level security', t);
    execute format('create policy %I on public.%I for select to authenticated '
                   'using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> ''is_anonymous'')::boolean, false) = false)',
                   'members read ' || replace(t, '_', ' '), t);
    -- no direct reads with the publishable key alone
    execute format('revoke select on public.%I from anon', t);
    execute format('grant select on public.%I to authenticated', t);
  end loop;

  -- The views use security_invoker, so the policies above apply to them too.
  foreach t in array array['channel_usage', 'daily_usage', 'latest_totals', 'machine_periods'] loop
    if to_regclass('public.' || t) is null then
      raise notice 'skipped view %: not created yet', t;
      continue;
    end if;
    execute format('revoke select on public.%I from anon', t);
    execute format('grant select on public.%I to authenticated', t);
  end loop;
end
$do$;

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
