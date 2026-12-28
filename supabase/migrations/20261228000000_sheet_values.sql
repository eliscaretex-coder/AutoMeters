-- =============================================================================
--  Counters typed by hand for the weekly spreadsheet ("Week close" on the page)
--
--  The weekly spreadsheet needs one counter value per meter, read on Monday
--  morning. Meters with a reader fill themselves in. Meters without one (the
--  Mains Council meter, machines still being installed) are typed on the page
--  and stored here, so they are there next week and on every computer.
--
--  One row per Monday and spreadsheet row. row_key is the name the page gives
--  to the row: 'mains', 'canteen', 'chemical', 'boiler', 'washer9-warm'...
--  value is the counter as shown on the meter, in the unit of the spreadsheet
--  (Mains in m³, the others in counts).
--
--  This is the only table the page can write to, and only when logged in. The
--  readings sent by the meters cannot be changed from the page.
--
--  Run once in the Supabase SQL Editor (after the earlier files). Safe to run
--  again. Until it is run, the page keeps the typed values in the browser.
-- =============================================================================

create table if not exists public.sheet_values (
  monday      date not null check (extract(isodow from monday) = 1),  -- the day of the reading
  row_key     text not null check (row_key ~ '^[a-z0-9-]{1,40}$'),
  value       numeric(14, 3) not null check (value >= 0),
  updated_at  timestamptz not null default now(),
  primary key (monday, row_key)
);
comment on table public.sheet_values is 'Counters typed on the web page for meters without a reader (weekly spreadsheet).';

alter table public.sheet_values enable row level security;
revoke all on public.sheet_values from anon, authenticated;
grant select, insert, update, delete on public.sheet_values to authenticated;

-- "Member" = logged in with a real account, as for the other tables
drop policy if exists "members use sheet values" on public.sheet_values;
create policy "members use sheet values" on public.sheet_values
  for all to authenticated
  using ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false)
  with check ((select auth.uid()) is not null and coalesce(((select auth.jwt()) ->> 'is_anonymous')::boolean, false) = false);

notify pgrst, 'reload schema';
