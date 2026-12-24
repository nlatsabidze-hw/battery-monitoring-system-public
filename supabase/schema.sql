-- ============================================================
--  BATTERY MONITORING SYSTEM — Supabase schema (monitoring core)
--
--  Run it in:  Supabase Dashboard -> SQL Editor -> New query
--
--  This is the part the sensor nodes, the desk display and the
--  dashboard all share: the reading stream, the per-node config,
--  the state-of-charge maths and the retention job.
--
--  The access model is deliberate. There is no login: every client
--  — three ESP32 nodes, a desk display and a browser — holds the
--  same publishable (anon) key, and that key is readable by anyone
--  who opens the dashboard. So the key is treated as public, and
--  the database is written so that a public key still cannot do
--  any real damage: see the GRANTS section.
--
--  schema_test.sql holds the assertions for soc_from_v() and
--  battery_capacity() — the two functions every number on the
--  dashboard and the desk display comes from — and for the guards
--  on the reading stream. It seeds its own test packs and rolls
--  the whole run back.
-- ============================================================

-- ------------------------------------------------------------
-- 1) sensor_nodes — one row per installed node
--    Calibration lives here, not in firmware, so a node can be
--    re-calibrated without a reflash.
-- ------------------------------------------------------------
create table if not exists public.sensor_nodes (
  id               bigint generated always as identity primary key,
  mac              text      not null unique,   -- node identity, set at provisioning
  stacker_id       integer   not null unique,   -- which truck it is bolted to
  name             text      not null default '',

  -- pack
  nominal_v        numeric   not null default 36.0,
  chemistry        text      not null default 'lead',   -- 'lead' | 'lifepo4'
  capacity_ah      numeric,                             -- rated amp-hours

  -- voltage front end: ADC volts * divider_ratio * cal = pack volts
  divider_ratio    numeric   not null default 23.0,
  cal              numeric   not null default 1.0000,

  -- current front end (YHDC HSTS30 split-core Hall sensor)
  current_mv_per_a numeric,                             -- sensor slope
  current_offset_a numeric,                             -- zero-current trim

  -- status, written by the node itself on every boot / heartbeat
  fw_version       integer,
  booted_at        timestamptz,
  rssi             integer,
  status_at        timestamptz,

  updated_at       timestamptz not null default now()
);

-- ------------------------------------------------------------
-- 2) readings — the measurement stream
--    One row per sample: pack volts, and pack amps where the node
--    has a clamp (positive = charging, negative = discharging).
-- ------------------------------------------------------------
create table if not exists public.readings (
  id            bigint generated always as identity primary key,
  stacker_id    integer     not null,
  voltage       numeric     not null,
  current       numeric,                                  -- null on volts-only nodes
  created_at    timestamptz not null default now(),
  created_local timestamp                                 -- filled by the trigger below
);

-- "latest reading per stacker" and every windowed query go through this
create index if not exists readings_stacker_time_idx
  on public.readings (stacker_id, created_at desc);

-- ------------------------------------------------------------
--  Sanity guards on the reading stream
--
--  The publishable key is public by design, so anyone who reads the
--  dashboard source can POST a reading. RLS already makes this table
--  append-only — no history can be erased — but nothing stopped
--  nonsense being added.
--
--  These reject the obviously-impossible at the database edge. They
--  do not stop someone who posts plausible values; they do stop
--  casual junk, and they catch a misconfigured node before its
--  readings poison the capacity maths.
--
--  The bounds are deliberately wide. Real data spans 3.9-42.9 V and
--  -2.5 to 14 A, and the Hall sensor is rated 500 A, so nothing
--  legitimate comes near them.
-- ------------------------------------------------------------
alter table public.readings
  add constraint readings_voltage_sane
  check (voltage >= 0 and voltage <= 100);

alter table public.readings
  add constraint readings_current_sane
  check (current is null or (current >= -600 and current <= 600));

-- One node per truck. Always true, never enforced until now.
alter table public.sensor_nodes
  add constraint sensor_nodes_stacker_id_key unique (stacker_id);

-- A reading must belong to a node that exists. No ON DELETE CASCADE:
-- deleting a node must not become a way to delete a month of readings.
alter table public.readings
  add constraint readings_stacker_fk
  foreign key (stacker_id) references public.sensor_nodes (stacker_id);

-- Postgres stores created_at in UTC. The warehouse reads its own clock, and
-- eyeballing raw rows in UTC caused enough confusion to be worth a column.
create or replace function public.set_created_local()
returns trigger
language plpgsql
set search_path to ''
as $$
begin
  new.created_local := new.created_at at time zone 'America/New_York';
  return new;
end;
$$;

drop trigger if exists trg_set_created_local on public.readings;
create trigger trg_set_created_local
  before insert or update of created_at on public.readings
  for each row execute function public.set_created_local();

-- ------------------------------------------------------------
-- 3) node_status_log — boot / heartbeat history, for field debugging
-- ------------------------------------------------------------
create table if not exists public.node_status_log (
  id         bigint generated always as identity primary key,
  stacker_id integer,
  rssi       integer,
  fw_version integer,
  logged_at  timestamptz not null default now()
);

-- ============================================================
--  STATE OF CHARGE
-- ============================================================

-- ------------------------------------------------------------
-- 4) soc_from_v — percent from a RESTING terminal voltage
--
--    Lead-acid open-circuit voltage is a usable fuel gauge, but only
--    while the pack is resting: under load it sags and under charge
--    the charger's voltage hides the pack's own. The table is per
--    12 V block, so it scales to 24 V and 36 V packs alike.
-- ------------------------------------------------------------
create or replace function public.soc_from_v(p_nominal numeric, p_chem text, p_v numeric)
returns numeric
language plpgsql
immutable
as $$
declare vt numeric[]; pt numeric[]; n int; x numeric; i int;
begin
  if p_chem = 'lifepo4' then
    vt := array[3.45,3.40,3.35,3.32,3.30,3.28,3.26,3.25,3.22,3.20,3.13,3.00,2.80];
    pt := array[100,99,90,80,70,60,50,40,30,20,10,5,0];
    x  := p_v / round(p_nominal/3.2);
  else
    vt := array[12.73,12.62,12.50,12.37,12.24,12.10,11.96,11.81,11.66,11.51,11.40];
    pt := array[100,90,80,70,60,50,40,30,20,10,0];
    x  := p_v / (p_nominal/12.0);
  end if;
  n := array_length(vt,1);
  if x >= vt[1] then return 100; end if;
  if x <= vt[n] then return 0;   end if;
  for i in 1..n-1 loop
    if x <= vt[i] and x >= vt[i+1] then
      return round(pt[i+1] + (x - vt[i+1])/(vt[i]-vt[i+1])*(pt[i]-pt[i+1]));
    end if;
  end loop;
  return 0;
end; $$;

-- ------------------------------------------------------------
-- 5) battery_capacity — the real fuel gauge
--
--    Voltage alone is wrong exactly when it matters most: a pack on
--    the charger reads the charger's voltage and looks full hours
--    before it is. So this counts coulombs instead.
--
--    It finds the most recent moment the pack's voltage was actually
--    meaningful — an ANCHOR — and integrates current forward from
--    there by the trapezoid rule:
--
--      * 'full' anchor — voltage above nominal*1.19 with the current
--        near zero: the pack had just finished charging, so 100%.
--      * 'rest' anchor — |I| < 1.5 A and at least 30 min clear of any
--        |I| >= 3 A: the pack has settled, so the OCV table applies.
--
--    A gap longer than 70 minutes between samples breaks the
--    integration (the node was offline and the charge is unknown),
--    and a node with no clamp at all falls back to the voltage
--    estimate, reporting method = 'voltage' so callers can say so.
--
--    STABLE, not materialised: it is cheap over a month of thinned
--    rows, and recomputing means a re-calibration takes effect at
--    once, with no stale cache to invalidate.
-- ------------------------------------------------------------
create or replace function public.battery_capacity()
returns table(stacker_id integer, capacity_ah numeric, remaining_ah numeric,
              remaining_wh numeric, pct numeric, method text, anchor_at timestamptz)
language sql
stable
as $$
  with cfg as (
    select sn.stacker_id, sn.capacity_ah, sn.nominal_v, sn.chemistry,
           sn.nominal_v*1.19 as full_v, sn.capacity_ah*sn.nominal_v as full_wh
    from sensor_nodes sn
  ),
  -- every reading, tagged with when that node was last drawing or taking real current
  marked as (
    select r.stacker_id, r.created_at, r.voltage, r.current,
           max(case when abs(r.current) >= 3.0 then r.created_at end) over (
             partition by r.stacker_id order by r.created_at
             rows between unbounded preceding and 1 preceding) as last_busy
    from readings r join cfg c on c.stacker_id = r.stacker_id
    where r.current is not null and c.capacity_ah is not null
      and r.created_at > now() - interval '14 days'
  ),
  rest_anchor as (
    select distinct on (stacker_id)
           stacker_id, created_at as anchor_at, voltage as anchor_v, 'rest'::text as kind
    from marked
    where abs(current) < 1.5
      and (last_busy is null or created_at - last_busy >= interval '30 min')
    order by stacker_id, created_at desc
  ),
  full_anchor as (
    select distinct on (m.stacker_id)
           m.stacker_id, m.created_at as anchor_at, m.voltage as anchor_v, 'full'::text as kind
    from marked m join cfg c on c.stacker_id = m.stacker_id
    where m.voltage >= c.full_v and m.current < 2.0 and m.current > -2.0
    order by m.stacker_id, m.created_at desc
  ),
  anchors as (
    select distinct on (stacker_id) stacker_id, anchor_at, anchor_v, kind
    from (select * from rest_anchor union all select * from full_anchor) u
    order by stacker_id, anchor_at desc
  ),
  -- state of charge at the anchor: 100% if the pack was full, otherwise the OCV
  -- table, which at that moment is being used exactly as intended
  start0 as (
    select a.stacker_id, a.anchor_at, a.kind,
           case when a.kind = 'full' then 100.0
                else soc_from_v(c.nominal_v, c.chemistry, a.anchor_v) end as pct0
    from anchors a join cfg c on c.stacker_id = a.stacker_id
  ),
  seq as (
    select r.stacker_id, r.created_at, r.voltage, r.current,
           lag(r.created_at) over w as pt, lag(r.current) over w as pc, lag(r.voltage) over w as pv
    from readings r join start0 s on s.stacker_id=r.stacker_id and r.created_at >= s.anchor_at
    where r.current is not null
    window w as (partition by r.stacker_id order by r.created_at)
  ),
  integ as (
    select stacker_id,
      sum(0.5*(current+pc)*extract(epoch from (created_at-pt))/3600.0) as ah_delta,
      sum(0.5*(current*voltage+pc*pv)*extract(epoch from (created_at-pt))/3600.0) as wh_delta
    from seq where pt is not null and created_at-pt < interval '70 min'
    group by stacker_id
  ),
  latest as (
    select distinct on (r.stacker_id) r.stacker_id, r.voltage
    from readings r order by r.stacker_id, r.created_at desc
  ),
  calc as (
    select c.stacker_id, c.capacity_ah, c.full_wh, s.anchor_at, s.pct0,
           greatest(0, least(c.capacity_ah, c.capacity_ah*s.pct0/100.0 + coalesce(i.ah_delta,0))) as ah,
           greatest(0, least(c.full_wh,    c.full_wh*s.pct0/100.0    + coalesce(i.wh_delta,0))) as wh,
           l.voltage as last_v, c.nominal_v, c.chemistry
    from cfg c
    left join start0 s on s.stacker_id=c.stacker_id
    left join integ  i on i.stacker_id=c.stacker_id
    left join latest l on l.stacker_id=c.stacker_id
  )
  select stacker_id, capacity_ah,
    case when capacity_ah is null then null
         when anchor_at is not null then round(ah::numeric,1)
         when last_v is not null then round((soc_from_v(nominal_v,chemistry,last_v)/100.0*capacity_ah)::numeric,1)
         else null end,
    case when capacity_ah is null then null
         when anchor_at is not null then round(wh::numeric,0)
         when last_v is not null then round((soc_from_v(nominal_v,chemistry,last_v)/100.0*full_wh)::numeric,0)
         else null end,
    case when capacity_ah is null then null
         when anchor_at is not null then round((ah/capacity_ah*100)::numeric,0)
         when last_v is not null then round(soc_from_v(nominal_v,chemistry,last_v)::numeric,0)
         else null end,
    case when capacity_ah is null then null
         when anchor_at is not null then 'coulomb'
         when last_v is not null then 'voltage'
         else null end,
    anchor_at
  from calc order by stacker_id;
$$;

-- ============================================================
--  RETENTION
-- ============================================================

-- ------------------------------------------------------------
-- 6) thin_and_prune_readings — keep the history worth reading
--
--    Three nodes at one sample a minute is ~130k rows a month and
--    grows without end, nearly all of it describing a battery that
--    did not change. Recent detail is what anyone actually looks at,
--    so: full 1-minute resolution for the last ~4 hours, true hourly
--    means before that, and nothing older than a month.
--
--    "True" means the surviving row CARRIES the hour's mean — the
--    hour is averaged first and then collapsed, rather than one
--    sample being picked to stand for sixty.
-- ------------------------------------------------------------
create or replace function public.thin_and_prune_readings()
returns void
language plpgsql
security definer
set search_path to 'public'
as $$
begin
  -- Step 1: write the hour's mean onto the row that is going to survive.
  --
  -- Only whole elapsed hours are touched: date_trunc on the cutoff means an
  -- hour is left alone until all of it is past the 4 h mark, so a bucket is
  -- never averaged in two halves (which would make an average of averages and
  -- weight the halves wrongly). In practice full detail lives 4-5 h.
  --
  -- avg(current) skips NULLs, so an hour where only some rows carried current
  -- averages the ones that did, and an hour with none stays NULL.
  update public.readings r
     set voltage = b.avg_v,
         current = b.avg_c
    from (
      select (array_agg(id order by created_at desc, id desc))[1] as keep_id,
             round(avg(voltage), 3) as avg_v,
             round(avg(current), 3) as avg_c
        from public.readings
       where date_trunc('hour', created_at)
             < date_trunc('hour', now() - interval '4 hours')
       group by stacker_id, date_trunc('hour', created_at)
      having count(*) > 1            -- an hour already collapsed is left alone
    ) b
   where r.id = b.keep_id;

  -- Step 2: drop the rest of each of those hours. rn = 1 is the same row step 1
  -- just updated: both order by created_at desc, id desc.
  delete from public.readings r
   using (
     select id,
            row_number() over (partition by stacker_id, date_trunc('hour', created_at)
                               order by created_at desc, id desc) as rn
       from public.readings
      where date_trunc('hour', created_at)
            < date_trunc('hour', now() - interval '4 hours')
   ) d
   where r.id = d.id and d.rn > 1;

  -- Step 3: one month of history.
  delete from public.readings where created_at < now() - interval '1 month';
end;
$$;

-- Runs at 7 minutes past every hour (off the hour, so it never races the
-- nodes' own top-of-hour traffic).
-- Supabase Dashboard -> Database -> Extensions -> enable pg_cron first.
select cron.schedule('thin-prune-readings', '7 * * * *',
                     $$select public.thin_and_prune_readings();$$);

-- ============================================================
--  ROW LEVEL SECURITY
-- ============================================================

alter table public.readings       enable row level security;
alter table public.sensor_nodes   enable row level security;
alter table public.node_status_log enable row level security;

-- readings: anyone with the key may add a measurement and read the history.
create policy readings_insert on public.readings
  for insert to anon with check (true);
create policy readings_read on public.readings
  for select to anon using (true);

-- sensor_nodes: readable (the dashboard needs the pack config to draw
-- anything) and updatable, but see the column grants below — the UPDATE
-- policy is only half the story.
create policy sensor_nodes_read on public.sensor_nodes
  for select to anon using (true);
create policy sensor_nodes_update on public.sensor_nodes
  for update to anon using (true) with check (true);

create policy node_status_log_read on public.node_status_log
  for select to anon using (true);

-- ============================================================
--  GRANTS — where the real protection is
--
--  RLS decides WHICH ROWS a role may touch. Column grants decide
--  WHICH COLUMNS. With a key that everybody holds, the column
--  grants are what actually keep the data safe.
-- ============================================================

revoke all on public.readings, public.sensor_nodes, public.node_status_log from anon;

-- readings is APPEND-ONLY for the public key: no UPDATE, no DELETE.
-- A leaked key can add noise, which is visible and recoverable.
-- It cannot rewrite or erase history, which would not be.
grant select, insert on public.readings to anon;

-- sensor_nodes: read everything, but write ONLY the four status columns a
-- node reports about itself. Calibration (cal, divider_ratio,
-- current_mv_per_a, current_offset_a), pack config (nominal_v, chemistry,
-- capacity_ah) and identity (mac, stacker_id) are not grantable to anon,
-- so the public key cannot silently skew every future measurement.
grant select on public.sensor_nodes to anon;
grant update (fw_version, booted_at, rssi, status_at) on public.sensor_nodes to anon;

grant select on public.node_status_log to anon;

-- Nothing above grants TRUNCATE, which RLS does not cover at all.
