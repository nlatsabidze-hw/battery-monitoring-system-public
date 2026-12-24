-- ============================================================================
--  schema_test.sql — assertions for the two functions that decide
--  every number the dashboard and the desk display show:
--
--      soc_from_v()        voltage  -> percent, from the lead-acid OCV table
--      battery_capacity()  coulomb count forward from a trustworthy anchor
--
--  These are the numbers the whole project exists to get right, and a mistake
--  in either one looks perfectly reasonable on screen. That is exactly why
--  they are worth pinning down.
--
--  Everything runs inside one transaction that is rolled back at the end, so
--  the six test packs and their readings never reach the database and the
--  three real nodes are never touched.
--
--  Run:
--      psql "$DATABASE_URL" -v ON_ERROR_STOP=1 -f supabase/schema_test.sql
--
--  A clean run prints PASS on every row. A failure prints the row, says what
--  it wanted and what it got, and exits non-zero.
-- ============================================================================

begin;

create temp table t (
  n    serial,
  name text,
  want text,
  got  text
) on commit drop;


-- ----------------------------------------------------------------------------
--  soc_from_v() — pure arithmetic: no tables, no clock, no state.
--
--  The lead table is written per 12 V block, so a 36 V pack divides the
--  terminal voltage by three and a 24 V pack by two before looking it up.
--  If that scaling ever breaks, every percentage in the system is wrong.
-- ----------------------------------------------------------------------------
insert into t(name, want, got) values
  ('soc_from_v  36 V lead, 38.19 V is the top of the table',
     '100', soc_from_v(36.0, 'lead', 38.19)::text),

  ('soc_from_v  36 V lead, 36.30 V is half',
     '50',  soc_from_v(36.0, 'lead', 36.30)::text),

  ('soc_from_v  36 V lead, 36.51 V interpolates to 55 between the 50 and 60 points',
     '55',  soc_from_v(36.0, 'lead', 36.51)::text),

  ('soc_from_v  36 V lead, above the table clamps to 100',
     '100', soc_from_v(36.0, 'lead', 40.00)::text),

  ('soc_from_v  36 V lead, below the table clamps to 0',
     '0',   soc_from_v(36.0, 'lead', 33.00)::text),

  ('soc_from_v  24 V lead, 24.20 V is half, so the per-block scaling holds',
     '50',  soc_from_v(24.0, 'lead', 24.20)::text);


-- ----------------------------------------------------------------------------
--  battery_capacity() — six test packs, each 36 V and 625 Ah, each built to
--  exercise exactly one branch. Stacker ids are in the 9900s so they cannot
--  collide with a real truck.
-- ----------------------------------------------------------------------------
insert into sensor_nodes (mac, stacker_id, name, nominal_v, chemistry, capacity_ah)
select 'test:' || id, id, 'test pack ' || id, 36, 'lead', 625
from (values (9901), (9902), (9903), (9904), (9905), (9906)) v(id);

-- t0 is three hours ago, so every row lands in the past and inside the function's 14-day window.
-- Columns: stacker, volts, amps (+ into the pack), minutes after t0.
insert into readings (stacker_id, voltage, current, created_at)
select r.sid, r.v, r.c, now() - interval '3 hours' + make_interval(mins => r.m)
from (values
  -- 9901  charging. Rest anchor at 50%, then +10 A measured an hour later.
  --       The trapezoid over that one hour is (0 + 10) / 2 * 1 h = 5 Ah.
  (9901, 36.30,    0.0,  0),
  (9901, 38.00,   10.0, 60),

  -- 9902  the same charge, but the node was offline for 90 minutes. Longer
  --       than the 70-minute limit, so the gap must NOT be integrated across:
  --       whatever happened in it is unknown, and guessing would be worse
  --       than admitting the pack has not moved.
  (9902, 36.30,    0.0,  0),
  (9902, 38.00,   10.0, 90),

  -- 9903  discharging. The same hour at -10 A has to subtract, not add.
  (9903, 36.30,    0.0,  0),
  (9903, 35.00,  -10.0, 60),

  -- 9904  full anchor. Above nominal * 1.19 with the current nearly zero
  --       means the charge just finished, so the pack is 100% by definition.
  --       1.8 A is inside the full window but outside the rest window, which
  --       keeps this case unambiguous.
  (9904, 43.00,    1.8,  0),

  -- 9905  a volts-only node: no clamp, so no current and no anchor. It has
  --       to fall back to the voltage estimate and SAY so, rather than
  --       quietly reporting a coulomb count it never made.
  (9905, 36.30,   null,  0),

  -- 9906  sustained heavy charge. Two hours at 400 A is more than the pack
  --       can hold, so the running total must clamp at the rated capacity
  --       instead of reporting more. Readings stay an hour apart so every
  --       gap is inside the 70-minute limit and all of it integrates.
  (9906, 36.30,    0.0,  0),
  (9906, 40.00,  400.0, 60),
  (9906, 41.00,  400.0, 120)
) as r(sid, v, c, m);


insert into t(name, want, got)
select 'battery_capacity  9901 charging: one hour at +10 A adds 5 Ah to 312.5',
       '317.5', remaining_ah::text from battery_capacity() where stacker_id = 9901;

insert into t(name, want, got)
select 'battery_capacity  9901 charging: 317.5 of 625 Ah rounds to 51%',
       '51', pct::text from battery_capacity() where stacker_id = 9901;

insert into t(name, want, got)
select 'battery_capacity  9902 gap: 90 minutes is past the limit, so nothing is added',
       '312.5', remaining_ah::text from battery_capacity() where stacker_id = 9902;

insert into t(name, want, got)
select 'battery_capacity  9902 gap: the anchor still holds, so this is a real count',
       'coulomb', method from battery_capacity() where stacker_id = 9902;

insert into t(name, want, got)
select 'battery_capacity  9903 discharging: one hour at -10 A takes 5 Ah off 312.5',
       '307.5', remaining_ah::text from battery_capacity() where stacker_id = 9903;

insert into t(name, want, got)
select 'battery_capacity  9904 full anchor: a just-charged pack reads 100%',
       '100', pct::text from battery_capacity() where stacker_id = 9904;

insert into t(name, want, got)
select 'battery_capacity  9905 no clamp: falls back to the voltage estimate',
       'voltage', method from battery_capacity() where stacker_id = 9905;

insert into t(name, want, got)
select 'battery_capacity  9905 no clamp: and that estimate is the OCV table value',
       '50', pct::text from battery_capacity() where stacker_id = 9905;

insert into t(name, want, got)
select 'battery_capacity  9906 clamp: a count over capacity is held at the rating',
       '100', pct::text from battery_capacity() where stacker_id = 9906;


-- ----------------------------------------------------------------------------
--  The sanity guards on the reading stream.
--
--  The publishable key is public, so these constraints are the only thing
--  between a curious stranger and nonsense in the capacity maths. Each case
--  below tries an insert that must be refused, and one that must not be.
-- ----------------------------------------------------------------------------
do $guards$
declare
  ok boolean;
begin
  begin
    insert into readings (stacker_id, voltage, current) values (9901, 36.5, -3.2);
    ok := true;
  exception when others then ok := false;
  end;
  insert into t(name, want, got) values
    ('guard  an ordinary reading is still accepted', 'accepted',
     case when ok then 'accepted' else 'refused' end);

  begin
    insert into readings (stacker_id, voltage, current) values (9901, 500, 0);
    ok := false;
  exception when check_violation then ok := true;
  end;
  insert into t(name, want, got) values
    ('guard  500 V is refused', 'refused',
     case when ok then 'refused' else 'accepted' end);

  begin
    insert into readings (stacker_id, voltage, current) values (9901, -12, 0);
    ok := false;
  exception when check_violation then ok := true;
  end;
  insert into t(name, want, got) values
    ('guard  a negative voltage is refused', 'refused',
     case when ok then 'refused' else 'accepted' end);

  begin
    insert into readings (stacker_id, voltage, current) values (9901, 36.5, 900);
    ok := false;
  exception when check_violation then ok := true;
  end;
  insert into t(name, want, got) values
    ('guard  900 A is refused (the clamp is rated 500)', 'refused',
     case when ok then 'refused' else 'accepted' end);

  begin
    insert into readings (stacker_id, voltage, current) values (4242, 36.5, 0);
    ok := false;
  exception when foreign_key_violation then ok := true;
  end;
  insert into t(name, want, got) values
    ('guard  a reading for a truck that does not exist is refused', 'refused',
     case when ok then 'refused' else 'accepted' end);

  begin
    insert into readings (stacker_id, voltage, current) values (9905, 36.5, null);
    ok := true;
  exception when others then ok := false;
  end;
  insert into t(name, want, got) values
    ('guard  a volts-only node may still report no current', 'accepted',
     case when ok then 'accepted' else 'refused' end);
end $guards$;


-- ----------------------------------------------------------------------------
--  Report every row, then fail loudly if any of them did not match.
-- ----------------------------------------------------------------------------
select n,
       case when want is not distinct from got then 'PASS' else 'FAIL' end as result,
       name, want, got
from t
order by n;

do $$
declare
  bad   int;
  total int;
begin
  select count(*) filter (where want is distinct from got), count(*)
    into bad, total
    from t;

  if bad > 0 then
    raise exception '% of % assertions failed', bad, total;
  end if;

  raise notice 'all % assertions passed', total;
end $$;

rollback;
