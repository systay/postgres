--
-- A small database shaped after TPC-H, for tpch_queries.sql.
--
-- The data is generated deterministically, then dirtied: NULLs in join,
-- grouping and aggregated columns, duplicate partsupp rows, and orders
-- without lineitems.  Every constraint the dirty data still satisfies is
-- declared, so the planner can still use them in its proofs.
--

CREATE TABLE region (
	r_regionkey int PRIMARY KEY,
	r_name text NOT NULL,
	r_comment text NOT NULL
);

CREATE TABLE nation (
	n_nationkey int PRIMARY KEY,
	n_name text NOT NULL,
	n_regionkey int NOT NULL,
	n_comment text NOT NULL
);

CREATE TABLE supplier (
	s_suppkey int PRIMARY KEY,
	s_name text NOT NULL,
	s_address text NOT NULL,
	s_nationkey int,
	s_phone text NOT NULL,
	s_acctbal numeric(12,2) NOT NULL,
	s_comment text NOT NULL
);

CREATE TABLE customer (
	c_custkey int PRIMARY KEY,
	c_name text NOT NULL,
	c_address text NOT NULL,
	c_nationkey int,
	c_phone text NOT NULL,
	c_acctbal numeric(12,2) NOT NULL,
	c_mktsegment text NOT NULL,
	c_comment text NOT NULL
);

CREATE TABLE part (
	p_partkey int PRIMARY KEY,
	p_name text NOT NULL,
	p_mfgr text NOT NULL,
	p_brand text,
	p_type text,
	p_size int NOT NULL,
	p_container text NOT NULL,
	p_retailprice numeric(12,2) NOT NULL,
	p_comment text NOT NULL
);

-- Duplicate rows, so no primary key.
CREATE TABLE partsupp (
	ps_partkey int NOT NULL,
	ps_suppkey int NOT NULL,
	ps_availqty int NOT NULL,
	ps_supplycost numeric(12,2) NOT NULL,
	ps_comment text NOT NULL
);

CREATE TABLE orders (
	o_orderkey int PRIMARY KEY,
	o_custkey int,
	o_orderstatus text NOT NULL,
	o_totalprice numeric(12,2) NOT NULL,
	o_orderdate date NOT NULL,
	o_orderpriority text NOT NULL,
	o_clerk text NOT NULL,
	o_shippriority int NOT NULL,
	o_comment text NOT NULL
);

CREATE TABLE lineitem (
	l_orderkey int NOT NULL,
	l_partkey int NOT NULL,
	l_suppkey int,
	l_linenumber int NOT NULL,
	l_quantity numeric(12,2) NOT NULL,
	l_extendedprice numeric(12,2) NOT NULL,
	l_discount numeric(12,2),
	l_tax numeric(12,2) NOT NULL,
	l_returnflag text NOT NULL,
	l_linestatus text NOT NULL,
	l_shipdate date NOT NULL,
	l_commitdate date NOT NULL,
	l_receiptdate date NOT NULL,
	l_shipinstruct text NOT NULL,
	l_shipmode text NOT NULL,
	l_comment text NOT NULL,
	PRIMARY KEY (l_orderkey, l_linenumber)
);

INSERT INTO region VALUES
	(0, 'AFRICA', 'r0'), (1, 'AMERICA', 'r1'), (2, 'ASIA', 'r2'),
	(3, 'EUROPE', 'r3'), (4, 'MIDDLE EAST', 'r4');

INSERT INTO nation VALUES
	(0, 'ALGERIA', 0, 'n0'), (1, 'ARGENTINA', 1, 'n1'),
	(2, 'BRAZIL', 1, 'n2'), (3, 'CANADA', 1, 'n3'),
	(4, 'EGYPT', 4, 'n4'), (5, 'ETHIOPIA', 0, 'n5'),
	(6, 'FRANCE', 3, 'n6'), (7, 'GERMANY', 3, 'n7'),
	(8, 'INDIA', 2, 'n8'), (9, 'INDONESIA', 2, 'n9'),
	(10, 'IRAN', 4, 'n10'), (11, 'IRAQ', 4, 'n11'),
	(12, 'JAPAN', 2, 'n12'), (13, 'JORDAN', 4, 'n13'),
	(14, 'KENYA', 0, 'n14'), (15, 'MOROCCO', 0, 'n15'),
	(16, 'MOZAMBIQUE', 0, 'n16'), (17, 'PERU', 1, 'n17'),
	(18, 'CHINA', 2, 'n18'), (19, 'ROMANIA', 3, 'n19'),
	(20, 'SAUDI ARABIA', 4, 'n20'), (21, 'VIETNAM', 2, 'n21'),
	(22, 'RUSSIA', 3, 'n22'), (23, 'UNITED KINGDOM', 3, 'n23'),
	(24, 'UNITED STATES', 1, 'n24');

-- Ten suppliers in ten nations, among them FRANCE, GERMANY, CANADA and
-- SAUDI ARABIA, and nations in ASIA, EUROPE and AMERICA.
INSERT INTO supplier
SELECT k, 'Supplier#' || lpad(k::text, 9, '0'), 'addr' || k, (k * 7) % 25,
	   ((k * 7) % 25 + 10) || '-' || lpad((k * 131 % 1000)::text, 3, '0'),
	   ((k * 37) % 1100 - 100)::numeric(12,2),
	   CASE WHEN k % 4 = 0 THEN 'Customer Complaints' ELSE 'quiet' END
FROM generate_series(1, 10) k;

INSERT INTO customer
SELECT k, 'Customer#' || lpad(k::text, 9, '0'), 'addr' || k, (k * 3) % 25,
	   ((k * 3) % 25 + 10) || '-' || lpad((k * 17 % 1000)::text, 3, '0'),
	   ((k * 53) % 1100 - 100)::numeric(12,2),
	   (ARRAY['AUTOMOBILE', 'BUILDING', 'FURNITURE', 'HOUSEHOLD',
			  'MACHINERY'])[k % 5 + 1],
	   'c' || k
FROM generate_series(1, 150) k;

INSERT INTO part
SELECT k,
	   (ARRAY['forest', 'green', 'almond', 'blue', 'red', 'ivory', 'khaki',
			  'lace', 'navy', 'olive'])[k % 10 + 1] || ' ' ||
	   (ARRAY['forest', 'green', 'almond', 'blue', 'red', 'ivory', 'khaki',
			  'lace', 'navy', 'olive'])[(k * 3) % 10 + 1],
	   'Manufacturer#' || (k % 5 + 1),
	   'Brand#' || (k % 5 + 1) || ((k / 5) % 5 + 1),
	   (ARRAY['STANDARD', 'SMALL', 'MEDIUM', 'LARGE', 'ECONOMY',
			  'PROMO'])[k % 6 + 1] || ' ' ||
	   (ARRAY['ANODIZED', 'BURNISHED', 'PLATED', 'POLISHED',
			  'BRUSHED'])[(k / 6) % 5 + 1] || ' ' ||
	   (ARRAY['TIN', 'NICKEL', 'BRASS', 'STEEL', 'COPPER'])[(k / 30) % 5 + 1],
	   k % 50 + 1,
	   (ARRAY['SM', 'LG', 'MED', 'JUMBO', 'WRAP'])[(k / 3) % 5 + 1] || ' ' ||
	   (ARRAY['CASE', 'BOX', 'BAG', 'JAR', 'PKG', 'PACK', 'CAN',
			  'DRUM'])[(k / 7) % 8 + 1],
	   (900 + k % 200 + (k % 100) / 100.0)::numeric(12,2),
	   'p' || k
FROM generate_series(1, 200) k;

-- Four suppliers per part.
INSERT INTO partsupp
SELECT p, (p + i * 2) % 10 + 1, (p * (i + 1) * 31) % 9999 + 1,
	   ((p * 7 + i * 13) % 1000 + 1)::numeric(12,2), 'ps'
FROM generate_series(1, 200) p, generate_series(0, 3) i;

-- A third of the customers have no orders.
INSERT INTO orders
SELECT k,
	   CASE WHEN ((k * 7) % 150 + 1) % 3 = 0 THEN (k * 7) % 150 + 2
			ELSE (k * 7) % 150 + 1 END,
	   (ARRAY['F', 'O', 'P'])[k % 3 + 1],
	   ((k * 97) % 400000 / 100.0 + 1000)::numeric(12,2),
	   date '1992-01-01' + (k * 37) % 2400,
	   (ARRAY['1-URGENT', '2-HIGH', '3-MEDIUM', '4-NOT SPECIFIED',
			  '5-LOW'])[k % 5 + 1],
	   'Clerk#' || (k % 20),
	   0,
	   CASE WHEN k % 13 = 0 THEN 'special requests' ELSE 'o' || k END
FROM generate_series(1, 1500) k;

-- One to seven lines per order, each from a supplier of its part.
INSERT INTO lineitem
SELECT o.o_orderkey, lp.partkey, (lp.partkey + (n % 4) * 2) % 10 + 1, n,
	   ((o.o_orderkey + n * 3) % 50 + 1)::numeric(12,2),
	   (((o.o_orderkey + n * 3) % 50 + 1) * (900 + lp.partkey % 200))::numeric(12,2),
	   (((o.o_orderkey + n) % 11) / 100.0)::numeric(12,2),
	   (((o.o_orderkey * n) % 9) / 100.0)::numeric(12,2),
	   (ARRAY['R', 'A', 'N'])[(o.o_orderkey + n) % 3 + 1],
	   (ARRAY['O', 'F'])[(o.o_orderkey * n) % 2 + 1],
	   o.o_orderdate + (n * 11 + o.o_orderkey) % 121 + 1,
	   o.o_orderdate + (o.o_orderkey + n * 5) % 90 + 30,
	   o.o_orderdate + (n * 11 + o.o_orderkey) % 121 + 1 + (o.o_orderkey + n) % 30 + 1,
	   (ARRAY['DELIVER IN PERSON', 'COLLECT COD', 'NONE',
			  'TAKE BACK RETURN'])[(o.o_orderkey + n) % 4 + 1],
	   (ARRAY['REG AIR', 'AIR', 'RAIL', 'SHIP', 'TRUCK', 'MAIL',
			  'FOB'])[(o.o_orderkey * 3 + n) % 7 + 1],
	   'l'
FROM orders o,
	 generate_series(1, o.o_orderkey % 7 + 1) n,
	 LATERAL (SELECT (o.o_orderkey * 13 + n * 7) % 200 + 1 AS partkey) lp;

-- Dirt.
UPDATE supplier SET s_nationkey = NULL WHERE s_suppkey = 5;
UPDATE customer SET c_nationkey = NULL WHERE c_custkey % 23 = 0;
UPDATE part SET p_brand = NULL WHERE p_partkey % 29 = 0;
UPDATE part SET p_type = NULL WHERE p_partkey % 31 = 0;
INSERT INTO partsupp SELECT * FROM partsupp WHERE ps_partkey % 37 = 0;
UPDATE orders SET o_custkey = NULL WHERE o_orderkey % 19 = 0;
UPDATE lineitem SET l_suppkey = NULL WHERE (l_orderkey + l_linenumber) % 17 = 0;
UPDATE lineitem SET l_discount = NULL WHERE (l_orderkey * l_linenumber) % 23 = 0;
DELETE FROM lineitem WHERE l_orderkey % 41 = 0;

CREATE INDEX ON supplier (s_nationkey);
CREATE INDEX ON customer (c_nationkey);
CREATE INDEX ON partsupp (ps_partkey, ps_suppkey);
CREATE INDEX ON partsupp (ps_suppkey);
CREATE INDEX ON orders (o_custkey);
CREATE INDEX ON orders (o_orderdate);
CREATE INDEX ON lineitem (l_partkey, l_suppkey);
CREATE INDEX ON lineitem (l_suppkey);
CREATE INDEX ON lineitem (l_shipdate);

VACUUM ANALYZE;

SELECT 'region' AS t, count(*) FROM region
UNION ALL SELECT 'nation', count(*) FROM nation
UNION ALL SELECT 'supplier', count(*) FROM supplier
UNION ALL SELECT 'customer', count(*) FROM customer
UNION ALL SELECT 'part', count(*) FROM part
UNION ALL SELECT 'partsupp', count(*) FROM partsupp
UNION ALL SELECT 'orders', count(*) FROM orders
UNION ALL SELECT 'lineitem', count(*) FROM lineitem
ORDER BY t;
