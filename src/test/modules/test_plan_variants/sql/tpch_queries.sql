--
-- Queries shaped after the 22 TPC-H queries, plus outer joins that put a
-- grouped relation on the nullable side, over the data from
-- tpch_setup.sql.  Most group the result of a join, where eager
-- aggregation may place a partial aggregate below it.  Every LIMIT comes
-- with an ORDER BY over all output columns, so the rows kept don't depend
-- on the plan.
--

-- Q1: pricing summary
SELECT l_returnflag, l_linestatus, sum(l_quantity) AS sum_qty,
	   sum(l_extendedprice) AS sum_base_price,
	   sum(l_extendedprice * (1 - l_discount)) AS sum_disc_price,
	   sum(l_extendedprice * (1 - l_discount) * (1 + l_tax)) AS sum_charge,
	   avg(l_quantity) AS avg_qty, avg(l_extendedprice) AS avg_price,
	   avg(l_discount) AS avg_disc, count(*) AS count_order
FROM lineitem
WHERE l_shipdate <= date '1998-12-01' - interval '90 day'
GROUP BY l_returnflag, l_linestatus
ORDER BY l_returnflag, l_linestatus;

-- Q2: minimum cost supplier
SELECT s_acctbal, s_name, n_name, p_partkey, p_mfgr
FROM part, supplier, partsupp, nation, region
WHERE p_partkey = ps_partkey AND s_suppkey = ps_suppkey
  AND p_size = 15 AND p_type LIKE '%BRASS'
  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey
  AND r_name = 'EUROPE'
  AND ps_supplycost = (
	SELECT min(ps_supplycost)
	FROM partsupp, supplier, nation, region
	WHERE p_partkey = ps_partkey AND s_suppkey = ps_suppkey
	  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey
	  AND r_name = 'EUROPE')
ORDER BY s_acctbal DESC, n_name, s_name, p_partkey, p_mfgr
LIMIT 100;

-- Q3: shipping priority
SELECT l_orderkey, sum(l_extendedprice * (1 - l_discount)) AS revenue,
	   o_orderdate, o_shippriority
FROM customer, orders, lineitem
WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey
  AND l_orderkey = o_orderkey
  AND o_orderdate < date '1995-03-15' AND l_shipdate > date '1995-03-15'
GROUP BY l_orderkey, o_orderdate, o_shippriority
ORDER BY revenue DESC NULLS LAST, o_orderdate, l_orderkey, o_shippriority
LIMIT 10;

-- Q4: order priority checking
SELECT o_orderpriority, count(*) AS order_count
FROM orders
WHERE o_orderdate >= date '1993-07-01'
  AND o_orderdate < date '1993-07-01' + interval '3 month'
  AND EXISTS (SELECT * FROM lineitem
			  WHERE l_orderkey = o_orderkey AND l_commitdate < l_receiptdate)
GROUP BY o_orderpriority
ORDER BY o_orderpriority;

-- Q5: local supplier volume
SELECT n_name, sum(l_extendedprice * (1 - l_discount)) AS revenue
FROM customer, orders, lineitem, supplier, nation, region
WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey
  AND l_suppkey = s_suppkey AND c_nationkey = s_nationkey
  AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey
  AND r_name = 'ASIA'
  AND o_orderdate >= date '1994-01-01'
  AND o_orderdate < date '1994-01-01' + interval '1 year'
GROUP BY n_name
ORDER BY revenue DESC, n_name;

-- Q6: forecasting revenue change
SELECT sum(l_extendedprice * l_discount) AS revenue
FROM lineitem
WHERE l_shipdate >= date '1994-01-01'
  AND l_shipdate < date '1994-01-01' + interval '1 year'
  AND l_discount BETWEEN 0.05 AND 0.07 AND l_quantity < 24;

-- Q7: volume shipping
SELECT supp_nation, cust_nation, l_year, sum(volume) AS revenue
FROM (SELECT n1.n_name AS supp_nation, n2.n_name AS cust_nation,
			 extract(year FROM l_shipdate) AS l_year,
			 l_extendedprice * (1 - l_discount) AS volume
	  FROM supplier, lineitem, orders, customer, nation n1, nation n2
	  WHERE s_suppkey = l_suppkey AND o_orderkey = l_orderkey
		AND c_custkey = o_custkey AND s_nationkey = n1.n_nationkey
		AND c_nationkey = n2.n_nationkey
		AND ((n1.n_name = 'FRANCE' AND n2.n_name = 'GERMANY')
			 OR (n1.n_name = 'GERMANY' AND n2.n_name = 'FRANCE'))
		AND l_shipdate BETWEEN date '1995-01-01' AND date '1996-12-31')
	 AS shipping
GROUP BY supp_nation, cust_nation, l_year
ORDER BY supp_nation, cust_nation, l_year;

-- Q8: national market share
SELECT o_year,
	   sum(CASE WHEN nation = 'BRAZIL' THEN volume ELSE 0 END) /
	   sum(volume) AS mkt_share
FROM (SELECT extract(year FROM o_orderdate) AS o_year,
			 l_extendedprice * (1 - l_discount) AS volume,
			 n2.n_name AS nation
	  FROM part, supplier, lineitem, orders, customer, nation n1,
		   nation n2, region
	  WHERE p_partkey = l_partkey AND s_suppkey = l_suppkey
		AND l_orderkey = o_orderkey AND o_custkey = c_custkey
		AND c_nationkey = n1.n_nationkey AND n1.n_regionkey = r_regionkey
		AND r_name = 'AMERICA' AND s_nationkey = n2.n_nationkey
		AND o_orderdate BETWEEN date '1995-01-01' AND date '1996-12-31'
		AND p_type LIKE 'ECONOMY%') AS all_nations
GROUP BY o_year
ORDER BY o_year;

-- Q9: product type profit
SELECT nation, o_year, sum(amount) AS sum_profit
FROM (SELECT n_name AS nation, extract(year FROM o_orderdate) AS o_year,
			 l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity
			 AS amount
	  FROM part, supplier, lineitem, partsupp, orders, nation
	  WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey
		AND ps_partkey = l_partkey AND p_partkey = l_partkey
		AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey
		AND p_name LIKE '%green%') AS profit
GROUP BY nation, o_year
ORDER BY nation, o_year DESC;

-- Q10: returned item reporting
SELECT c_custkey, c_name, sum(l_extendedprice * (1 - l_discount)) AS revenue,
	   c_acctbal, n_name, c_phone
FROM customer, orders, lineitem, nation
WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey
  AND o_orderdate >= date '1993-10-01'
  AND o_orderdate < date '1993-10-01' + interval '3 month'
  AND l_returnflag = 'R' AND c_nationkey = n_nationkey
GROUP BY c_custkey, c_name, c_acctbal, c_phone, n_name
ORDER BY revenue DESC NULLS LAST, c_custkey, c_name, c_acctbal, n_name,
		 c_phone
LIMIT 20;

-- Q11: important stock identification
SELECT ps_partkey, sum(ps_supplycost * ps_availqty) AS value
FROM partsupp, supplier, nation
WHERE ps_suppkey = s_suppkey AND s_nationkey = n_nationkey
  AND n_name = 'GERMANY'
GROUP BY ps_partkey
HAVING sum(ps_supplycost * ps_availqty) > (
	SELECT sum(ps_supplycost * ps_availqty) * 0.01
	FROM partsupp, supplier, nation
	WHERE ps_suppkey = s_suppkey AND s_nationkey = n_nationkey
	  AND n_name = 'GERMANY')
ORDER BY value DESC, ps_partkey;

-- Q12: shipping modes and order priority
SELECT l_shipmode,
	   sum(CASE WHEN o_orderpriority IN ('1-URGENT', '2-HIGH')
			THEN 1 ELSE 0 END) AS high_line_count,
	   sum(CASE WHEN o_orderpriority NOT IN ('1-URGENT', '2-HIGH')
			THEN 1 ELSE 0 END) AS low_line_count
FROM orders, lineitem
WHERE o_orderkey = l_orderkey AND l_shipmode IN ('MAIL', 'SHIP')
  AND l_commitdate < l_receiptdate AND l_shipdate < l_commitdate
  AND l_receiptdate >= date '1994-01-01'
  AND l_receiptdate < date '1994-01-01' + interval '1 year'
GROUP BY l_shipmode
ORDER BY l_shipmode;

-- Q13: customer distribution
SELECT c_count, count(*) AS custdist
FROM (SELECT c_custkey, count(o_orderkey)
	  FROM customer LEFT JOIN orders
		ON c_custkey = o_custkey AND o_comment NOT LIKE '%special%requests%'
	  GROUP BY c_custkey) AS c_orders (c_custkey, c_count)
GROUP BY c_count
ORDER BY custdist DESC, c_count DESC;

-- Q14: promotion effect
SELECT 100.00 * sum(CASE WHEN p_type LIKE 'PROMO%'
					THEN l_extendedprice * (1 - l_discount) ELSE 0 END) /
	   sum(l_extendedprice * (1 - l_discount)) AS promo_revenue
FROM lineitem, part
WHERE l_partkey = p_partkey
  AND l_shipdate >= date '1995-09-01'
  AND l_shipdate < date '1995-09-01' + interval '1 month';

-- Q15: top supplier
WITH revenue0 AS (
	SELECT l_suppkey AS supplier_no,
		   sum(l_extendedprice * (1 - l_discount)) AS total_revenue
	FROM lineitem
	WHERE l_shipdate >= date '1996-01-01'
	  AND l_shipdate < date '1996-01-01' + interval '3 month'
	GROUP BY l_suppkey)
SELECT s_suppkey, s_name, s_address, s_phone, total_revenue
FROM supplier, revenue0
WHERE s_suppkey = supplier_no
  AND total_revenue = (SELECT max(total_revenue) FROM revenue0)
ORDER BY s_suppkey;

-- Q16: parts/supplier relationship
SELECT p_brand, p_type, p_size, count(DISTINCT ps_suppkey) AS supplier_cnt
FROM partsupp, part
WHERE p_partkey = ps_partkey AND p_brand <> 'Brand#45'
  AND p_type NOT LIKE 'MEDIUM POLISHED%'
  AND p_size IN (49, 14, 23, 45, 19, 3, 36, 9)
  AND ps_suppkey NOT IN (SELECT s_suppkey FROM supplier
						 WHERE s_comment LIKE '%Customer%Complaints%')
GROUP BY p_brand, p_type, p_size
ORDER BY supplier_cnt DESC, p_brand, p_type, p_size;

-- Q17: small-quantity-order revenue
SELECT sum(l_extendedprice) / 7.0 AS avg_yearly
FROM lineitem, part
WHERE p_partkey = l_partkey AND p_brand = 'Brand#23'
  AND l_quantity < (SELECT 0.2 * avg(l_quantity) FROM lineitem
					WHERE l_partkey = p_partkey);

-- Q18: large volume customer
SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice,
	   sum(l_quantity)
FROM customer, orders, lineitem
WHERE o_orderkey IN (SELECT l_orderkey FROM lineitem GROUP BY l_orderkey
					 HAVING sum(l_quantity) > 200)
  AND c_custkey = o_custkey AND o_orderkey = l_orderkey
GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice
ORDER BY o_totalprice DESC, o_orderdate, o_orderkey, c_name, c_custkey, 6
LIMIT 100;

-- Q19: discounted revenue
SELECT sum(l_extendedprice * (1 - l_discount)) AS revenue
FROM lineitem, part
WHERE (p_partkey = l_partkey AND p_brand = 'Brand#12'
	   AND p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG')
	   AND l_quantity >= 1 AND l_quantity <= 11
	   AND p_size BETWEEN 1 AND 5
	   AND l_shipmode IN ('AIR', 'REG AIR')
	   AND l_shipinstruct = 'DELIVER IN PERSON')
   OR (p_partkey = l_partkey AND p_brand = 'Brand#23'
	   AND p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK')
	   AND l_quantity >= 10 AND l_quantity <= 20
	   AND p_size BETWEEN 1 AND 10
	   AND l_shipmode IN ('AIR', 'REG AIR')
	   AND l_shipinstruct = 'DELIVER IN PERSON')
   OR (p_partkey = l_partkey AND p_brand = 'Brand#34'
	   AND p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG')
	   AND l_quantity >= 20 AND l_quantity <= 30
	   AND p_size BETWEEN 1 AND 15
	   AND l_shipmode IN ('AIR', 'REG AIR')
	   AND l_shipinstruct = 'DELIVER IN PERSON');

-- Q20: potential part promotion
SELECT s_name, s_address
FROM supplier, nation
WHERE s_suppkey IN (
	SELECT ps_suppkey FROM partsupp
	WHERE ps_partkey IN (SELECT p_partkey FROM part
						 WHERE p_name LIKE 'forest%')
	  AND ps_availqty > (SELECT 0.5 * sum(l_quantity) FROM lineitem
						 WHERE l_partkey = ps_partkey
						   AND l_suppkey = ps_suppkey
						   AND l_shipdate >= date '1994-01-01'
						   AND l_shipdate < date '1994-01-01' + interval '1 year'))
  AND s_nationkey = n_nationkey AND n_name = 'CANADA'
ORDER BY s_name, s_address;

-- Q21: suppliers who kept orders waiting
SELECT s_name, count(*) AS numwait
FROM supplier, lineitem l1, orders, nation
WHERE s_suppkey = l1.l_suppkey AND o_orderkey = l1.l_orderkey
  AND o_orderstatus = 'F' AND l1.l_receiptdate > l1.l_commitdate
  AND EXISTS (SELECT * FROM lineitem l2
			  WHERE l2.l_orderkey = l1.l_orderkey
				AND l2.l_suppkey <> l1.l_suppkey)
  AND NOT EXISTS (SELECT * FROM lineitem l3
				  WHERE l3.l_orderkey = l1.l_orderkey
					AND l3.l_suppkey <> l1.l_suppkey
					AND l3.l_receiptdate > l3.l_commitdate)
  AND s_nationkey = n_nationkey AND n_name = 'SAUDI ARABIA'
GROUP BY s_name
ORDER BY numwait DESC, s_name
LIMIT 100;

-- Q22: global sales opportunity
SELECT cntrycode, count(*) AS numcust, sum(c_acctbal) AS totacctbal
FROM (SELECT substring(c_phone FROM 1 FOR 2) AS cntrycode, c_acctbal
	  FROM customer
	  WHERE substring(c_phone FROM 1 FOR 2)
			IN ('13', '31', '23', '29', '30', '18', '17')
		AND c_acctbal > (
			SELECT avg(c_acctbal) FROM customer
			WHERE c_acctbal > 0.00
			  AND substring(c_phone FROM 1 FOR 2)
				  IN ('13', '31', '23', '29', '30', '18', '17'))
		AND NOT EXISTS (SELECT * FROM orders WHERE o_custkey = c_custkey))
	 AS custsale
GROUP BY cntrycode
ORDER BY cntrycode;

-- O1: grouping over two left joins; customers without orders and orders
-- without lineitems count as rows of their own.
SELECT c_mktsegment, count(*), count(o_orderkey), count(l_orderkey),
	   sum(l_extendedprice)
FROM customer
	 LEFT JOIN orders ON o_custkey = c_custkey
	 LEFT JOIN lineitem ON l_orderkey = o_orderkey
GROUP BY c_mktsegment
ORDER BY c_mktsegment;

-- O2: the aggregated rows sit on the nullable side of the join.
SELECT n_name, count(o_orderkey), sum(o_totalprice), max(o_orderdate)
FROM nation
	 LEFT JOIN customer ON c_nationkey = n_nationkey
	 LEFT JOIN orders ON o_custkey = c_custkey
GROUP BY n_name
ORDER BY n_name;

-- O3: a full join, grouped by a column that is NULL for unmatched rows.
SELECT l_shipmode, count(*), count(o_orderkey), sum(o_totalprice)
FROM orders FULL JOIN lineitem
	 ON l_orderkey = o_orderkey AND l_shipdate < o_orderdate + 30
GROUP BY l_shipmode
ORDER BY l_shipmode;

-- O4: count(*) over duplicate partsupp rows and a supplier without a
-- nation.
SELECT n_name, count(*), sum(ps_availqty), count(DISTINCT ps_partkey)
FROM supplier
	 LEFT JOIN nation ON s_nationkey = n_nationkey
	 JOIN partsupp ON ps_suppkey = s_suppkey
GROUP BY n_name
ORDER BY n_name;
