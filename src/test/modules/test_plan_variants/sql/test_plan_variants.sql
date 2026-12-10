CREATE EXTENSION test_plan_variants;

CREATE TABLE tpv_a (id int PRIMARY KEY, b_id int, payload text);
CREATE TABLE tpv_b (id int PRIMARY KEY, val int);
CREATE TABLE tpv_c (id int PRIMARY KEY, b_val int);
CREATE INDEX tpv_a_b_id ON tpv_a (b_id);
INSERT INTO tpv_a SELECT g, g % 100, 'x' FROM generate_series(1, 1000) g;
INSERT INTO tpv_b SELECT g, g % 10 FROM generate_series(1, 100) g;
INSERT INTO tpv_c SELECT g, g % 10 FROM generate_series(1, 50) g;
ANALYZE tpv_a, tpv_b, tpv_c;

-- Nothing to vary: only the unadvised plan.
SELECT count(*) AS variants FROM plan_variants('SELECT 1');

-- A two-table join has several variants, each named by distinct advice
-- that reproduces its own plan.
SELECT count(*) > 1 AS several,
       count(*) = count(DISTINCT advice) AS distinct_advice,
       bool_and(roundtrip_ok) AS roundtrip_ok
FROM plan_variants('SELECT * FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id');

-- Both join orders, every join method, and index scans appear, including
-- plans the planner would never choose on cost.
SELECT bool_or(advice LIKE '%JOIN_ORDER(a b)%') AS a_drives,
       bool_or(advice LIKE '%JOIN_ORDER(b a)%') AS b_drives,
       bool_or(advice LIKE '%HASH_JOIN(%') AS hash_join,
       bool_or(advice LIKE '%MERGE_JOIN_%') AS merge_join,
       bool_or(advice LIKE '%NESTED_LOOP_%') AS nested_loop,
       bool_or(advice LIKE '%INDEX_SCAN(%') AS index_scan
FROM plan_variants('SELECT * FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id');

-- a and c share no join clause, so no variant joins them first.
SELECT count(*) > 1 AS several,
       bool_or(advice ~ 'JOIN_ORDER\((a c|c a)[ )]') AS cartesian_first
FROM plan_variants('SELECT * FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
                    JOIN tpv_c c ON c.b_val = b.val');

-- A semijoin can be done directly or by making one side unique.
SELECT bool_or(advice LIKE '%SEMIJOIN_UNIQUE(%') AS made_unique,
       bool_or(advice LIKE '%SEMIJOIN_NON_UNIQUE(%') AS direct
FROM plan_variants('SELECT * FROM tpv_a a
                    WHERE a.b_id IN (SELECT val FROM tpv_b)');

-- A subquery that is planned separately varies on its own.
SELECT count(*) > 1 AS several,
       bool_and(roundtrip_ok) AS roundtrip_ok
FROM plan_variants('SELECT * FROM (SELECT b_id, count(*) FROM tpv_a
                    GROUP BY b_id) s JOIN tpv_b b ON s.b_id = b.id');

-- A small budget samples the space instead of enumerating it.
SELECT count(*) BETWEEN 1 AND 6 AS sampled
FROM plan_variants('SELECT * FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
                    JOIN tpv_c c ON c.b_val = b.val', 5, 42);

-- Eager aggregation: the planner puts the partial aggregate at one level
-- only; advice can move it to another, and the variants should include
-- every level it can move it to.
LOAD 'pg_plan_advice';
SET min_eager_agg_group_size = 0;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT b.val, count(*), sum(a.id) FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
  JOIN tpv_c c ON c.b_val = b.val GROUP BY b.val;
BEGIN;
SET LOCAL pg_plan_advice.advice = 'EAGER_AGG(a) NO_EAGER_AGG(b c)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT b.val, count(*), sum(a.id) FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
  JOIN tpv_c c ON c.b_val = b.val GROUP BY b.val;
SET LOCAL pg_plan_advice.advice = 'EAGER_AGG((a b)) NO_EAGER_AGG(c)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT b.val, count(*), sum(a.id) FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
  JOIN tpv_c c ON c.b_val = b.val GROUP BY b.val;
-- b can't take it: sum(a.id) needs a column of a.
SET LOCAL pg_plan_advice.advice = 'EAGER_AGG(b) NO_EAGER_AGG(a c)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT b.val, count(*), sum(a.id) FROM tpv_a a JOIN tpv_b b ON a.b_id = b.id
  JOIN tpv_c c ON c.b_val = b.val GROUP BY b.val;
COMMIT;
SELECT DISTINCT m[1] AS placement
FROM plan_variants('SELECT b.val, count(*), sum(a.id) FROM tpv_a a
                    JOIN tpv_b b ON a.b_id = b.id
                    JOIN tpv_c c ON c.b_val = b.val GROUP BY b.val') v,
     regexp_matches(v.advice, '(?:^|[^_])(EAGER_AGG\([^\n]*\))', 'g') m
ORDER BY 1;
RESET min_eager_agg_group_size;

DROP TABLE tpv_a, tpv_b, tpv_c;
