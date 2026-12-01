-- =============================================================================
--  OPTIONAL, one time: shrink the readings already stored.
--
--  Run AFTER 20261201000000_compact_readings.sql. It does to the old rows what
--  submit_reading now does to new ones:
--  - Consecutive readings of a device with the same totals on every inlet (and
--    the same power-up, no power-up event) become one row: the first one,
--    with last_at = the last of them and sends = how many there were.
--  - readings.payload keeps only the extra details, once per power-up.
--  The litres used per reading, hour, day and week stay the same (the rows
--  removed all had 0 L used), and machine events are kept (they point to the
--  row that was kept).
--
--  It DELETES rows, so make a backup first if you want to be able to go back
--  (Database > Backups, or export the readings and reading_channels tables).
--
--  Run in the Supabase SQL Editor. Safe to run again (the second time it finds
--  nothing to merge). It runs in one transaction: all or nothing.
-- =============================================================================

begin;

-- Each reading with its totals as one value, to compare with the previous one
create temporary table t_rd on commit drop as
select r.id, r.device_id, r.created_at, r.boot_id,
       coalesce(r.last_at, r.created_at) as seen_at, r.sends,
       coalesce((select jsonb_agg(jsonb_build_object('channel', c.channel, 'litres', c.litres, 'pulses', c.pulses) order by c.channel)
                 from public.reading_channels c where c.reading_id = r.id), '[]'::jsonb) as totals,
       exists (select 1 from public.machine_events m where m.reading_id = r.id and m.power_up) as power_up
from public.readings r;

-- Runs of equal readings: a new run starts when the totals or the boot change, or at a power-up
create temporary table t_run on commit drop as
select id, device_id, seen_at, sends,
       sum(case when starts then 1 else 0 end) over (partition by device_id order by created_at, id) as run_no
from (
  select t.*,
         (lag(t.totals) over w is distinct from t.totals
          or lag(t.boot_id) over w is distinct from t.boot_id
          or lag(t.id) over w is null
          or t.power_up) as starts
  from t_rd t
  window w as (partition by t.device_id order by t.created_at, t.id)
) x;

create temporary table t_keep on commit drop as
select distinct on (device_id, run_no)
       device_id, run_no, id as keep_id
from t_run
order by device_id, run_no, seen_at, id;

create temporary table t_merge on commit drop as
select k.keep_id,
       max(r.seen_at) as last_seen,
       sum(r.sends)::int as sends,
       count(*) as n
from t_run r join t_keep k using (device_id, run_no)
group by k.keep_id;

-- Events that pointed to a removed reading now point to the reading kept
update public.machine_events m
   set reading_id = k.keep_id
  from t_run r join t_keep k using (device_id, run_no)
 where m.reading_id = r.id and r.id <> k.keep_id;

update public.readings r
   set last_at = case when m.last_seen > r.created_at then m.last_seen end,
       sends = m.sends
  from t_merge m
 where r.id = m.keep_id and m.n > 1;

delete from public.readings r
 using t_run x join t_keep k using (device_id, run_no)
 where r.id = x.id and x.id <> k.keep_id;   -- their reading_channels go with them (on delete cascade)

-- Slim payload: the extra details only on the first reading of each power-up,
-- the battery voltage on every reading
update public.readings r
   set payload = case when f.first_of_boot
                      then r.payload - array['token', 'channels', 'run', 'device', 'machine', 'fw', 'boot', 'seq', 'uptime_s', 'rssi', 'wakes']
                      else jsonb_strip_nulls(jsonb_build_object('battery_v', r.payload -> 'battery_v'))
                 end
  from (select id, lag(boot_id) over (partition by device_id order by created_at, id) is distinct from boot_id
                   or lag(id) over (partition by device_id order by created_at, id) is null as first_of_boot
        from public.readings) f
 where r.id = f.id;

commit;

-- The freed space is reused by new rows straight away. To also give it back
-- (smaller database size in the dashboard), run these three lines on their
-- own, in a NEW query, after the script above (they lock the table for a
-- moment; the devices just retry):
--
--   vacuum full public.readings;
--   vacuum full public.reading_channels;
--   vacuum full public.machine_events;
