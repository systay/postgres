LOAD 'pg_plan_advice';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE agg_dim (id int primary key, name text)
	WITH (autovacuum_enabled = false);
INSERT INTO agg_dim SELECT g, 'name' || (g % 10) FROM generate_series(1, 100) g;
VACUUM ANALYZE agg_dim;

CREATE TABLE agg_fact (id int not null, dim_id int not null, val int not null)
	WITH (autovacuum_enabled = false);
INSERT INTO agg_fact
	SELECT g, (g % 100) + 1, g % 7 FROM generate_series(1, 100000) g;
CREATE INDEX agg_fact_dim_id ON agg_fact (dim_id);
VACUUM ANALYZE agg_fact;

CREATE TABLE agg_other (id int primary key, dim_id int not null)
	WITH (autovacuum_enabled = false);
INSERT INTO agg_other SELECT g, (g % 100) + 1 FROM generate_series(1, 1000) g;
VACUUM ANALYZE agg_other;

-- Grouping one table: hashed or sorted.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, sum(val) FROM agg_fact f GROUP BY dim_id;
BEGIN;
SET LOCAL pg_plan_advice.advice = 'group_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, sum(val) FROM agg_fact f GROUP BY dim_id;
SET LOCAL pg_plan_advice.advice = 'hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, sum(val) FROM agg_fact f GROUP BY dim_id;
-- Advising both allows both; the one not used is reported as failed.
SET LOCAL pg_plan_advice.advice = 'hash_agg(f) group_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, sum(val) FROM agg_fact f GROUP BY dim_id;
COMMIT;

-- GROUP BY without aggregates can use a Group node.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'group_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id FROM agg_fact f GROUP BY dim_id;
COMMIT;

-- By default, eager aggregation puts a partial aggregate on agg_fact.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;

-- Forbid it, or ask for it with each strategy.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'no_eager_agg(f d)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;
SET LOCAL pg_plan_advice.advice = 'eager_agg(f) group_agg(f) hash_agg((f d))';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;
SET LOCAL pg_plan_advice.advice = 'eager_agg(f) hash_agg(f) group_agg((f d))';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;
-- Eager aggregation over all the grouped relations isn't eager aggregation.
SET LOCAL pg_plan_advice.advice = 'eager_agg((f d))';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;
-- Conflicting advice is not enforced.
SET LOCAL pg_plan_advice.advice = 'eager_agg(f) no_eager_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id GROUP BY d.name;
COMMIT;

-- With three tables, forbidding the lowest placement leaves the planner free
-- to place a partial aggregate higher up, or nowhere.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id
	  JOIN agg_other o ON o.dim_id = d.id
	 GROUP BY d.name;
BEGIN;
SET LOCAL pg_plan_advice.advice = 'no_eager_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id
	  JOIN agg_other o ON o.dim_id = d.id
	 GROUP BY d.name;
SET LOCAL pg_plan_advice.advice = 'eager_agg((f d)) no_eager_agg(o)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id
	  JOIN agg_other o ON o.dim_id = d.id
	 GROUP BY d.name;
SET LOCAL pg_plan_advice.advice = 'no_eager_agg(f d o)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT d.name, sum(f.val)
	  FROM agg_fact f JOIN agg_dim d ON f.dim_id = d.id
	  JOIN agg_other o ON o.dim_id = d.id
	 GROUP BY d.name;
COMMIT;

-- Making the nullable side of a semijoin unique is an aggregation step too.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'semijoin_unique(o) hash_agg(o)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM agg_dim d WHERE d.id IN (SELECT dim_id FROM agg_other o);
SET LOCAL pg_plan_advice.advice = 'semijoin_unique(o) group_agg(o)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM agg_dim d WHERE d.id IN (SELECT dim_id FROM agg_other o);
COMMIT;

-- A mixed Agg for grouping sets hashes, and sorts only for a grouping set
-- with columns that isn't hashed.  The empty set needs neither.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, sum(val) FROM agg_fact f GROUP BY GROUPING SETS ((dim_id), ());
SET LOCAL pg_plan_advice.advice = 'hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS ((dim_id), (dim_id, val), ());
-- varbit can't be hashed, so the planner sorts for every grouping set
-- even under hash_agg, which then fails.
SET LOCAL pg_plan_advice.advice = 'hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val::bit(8)::varbit AS v, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS ((dim_id), (val::bit(8)::varbit));
SET LOCAL pg_plan_advice.advice = 'hash_agg(f) group_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val::bit(8)::varbit AS v, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS ((dim_id), (val::bit(8)::varbit));
-- Nested grouping sets, as in the grouping sets regression test: here
-- every set with columns is hashed, so hash_agg alone is followed.
SET LOCAL pg_plan_advice.advice = 'hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS (dim_id, GROUPING SETS (dim_id, CUBE (val)));
-- Input sorted by an index scan can feed a sorted pass for dim_id while val
-- is hashed; if so, hash_agg alone fails, and allowing both is followed.
SET LOCAL pg_plan_advice.advice = 'index_scan(f public.agg_fact_dim_id) hash_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS ((dim_id), (val));
SET LOCAL pg_plan_advice.advice = 'index_scan(f public.agg_fact_dim_id) hash_agg(f) group_agg(f)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT dim_id, val, sum(id) FROM agg_fact f
	 GROUP BY GROUPING SETS ((dim_id), (val));
COMMIT;

DROP TABLE agg_fact, agg_dim, agg_other;
