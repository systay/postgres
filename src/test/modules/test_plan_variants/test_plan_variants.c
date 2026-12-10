/*-------------------------------------------------------------------------
 *
 * test_plan_variants.c
 *	  Test PostgreSQL by planning queries every way pg_plan_advice allows.
 *
 * plan_variants() lists the plan variants of one query, for debugging the
 * enumerator and for replaying a finding by hand.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *	  src/test/modules/test_plan_variants/test_plan_variants.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "funcapi.h"
#include "tcop/tcopprot.h"
#include "test_plan_variants.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(plan_variants);

void
_PG_init(void)
{
	tpv_enumerate_init();
	tpv_check_init();
}

/*
 * plan_variants(query text, max_candidates int, seed bigint)
 *
 * Returns one row per distinct plan variant: its number (0 is the plan
 * chosen without advice), the advice that forces it, its estimated total
 * cost, and whether that advice reproduces the same plan.
 */
Datum
plan_variants(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	char	   *query_string = text_to_cstring(PG_GETARG_TEXT_PP(0));
	int			max_candidates = PG_GETARG_INT32(1);
	int64		seed = PG_GETARG_INT64(2);
	List	   *raw;
	List	   *queries;
	Query	   *query;
	tpv_result *result;
	int			n = 0;

	raw = pg_parse_query(query_string);
	if (list_length(raw) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("plan_variants requires exactly one statement")));
	queries = pg_analyze_and_rewrite_fixedparams(linitial_node(RawStmt, raw),
												 query_string, NULL, 0, NULL);
	if (list_length(queries) != 1)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("plan_variants requires a statement that rewrites to one query")));
	query = linitial_node(Query, queries);
	if (query->commandType == CMD_UTILITY)
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("plan_variants cannot plan utility statements")));

	result = tpv_enumerate(query, query_string, 0, NULL, max_candidates,
						   (uint64) seed);
	if (result->first_error != NULL)
		ereport(NOTICE,
				(errmsg("%d candidates failed to plan", result->planning_errors),
				 errdetail("First error: %s", result->first_error)));

	InitMaterializedSRF(fcinfo, 0);
	foreach_ptr(tpv_variant, v, result->variants)
	{
		Datum		values[4];
		bool		nulls[4] = {0};

		values[0] = Int32GetDatum(n++);
		values[1] = CStringGetTextDatum(v->advice);
		values[2] = Float8GetDatum(v->total_cost);
		values[3] = BoolGetDatum(v->roundtrip_ok);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	return (Datum) 0;
}
