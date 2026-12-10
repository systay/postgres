/*-------------------------------------------------------------------------
 *
 * test_plan_variants.h
 *	  enumerate the plans pg_plan_advice can force for a query
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *	  src/test/modules/test_plan_variants/test_plan_variants.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef TEST_PLAN_VARIANTS_H
#define TEST_PLAN_VARIANTS_H

#include "nodes/params.h"
#include "nodes/parsenodes.h"
#include "nodes/pg_list.h"
#include "nodes/plannodes.h"

/*
 * One plan variant. advice is the advice pg_plan_advice generated from the
 * plan, so it names the plan exactly; two candidates that led to the same
 * plan produce one variant.
 */
typedef struct tpv_variant
{
	char	   *advice;
	double		total_cost;

	/*
	 * Planning again with the generated advice gave clean feedback and the
	 * same advice back. False means a bug in pg_plan_advice.
	 */
	bool		roundtrip_ok;
	char	   *roundtrip_detail;	/* what the second planning returned */
} tpv_variant;

typedef struct tpv_result
{
	/* Distinct variants; the first is the plan chosen without advice. */
	List	   *variants;

	/* Number of candidate advice strings the choices recorded allow. */
	double		space_size;

	/* Candidates planned, rejected (feedback not clean), and errors. */
	int			candidates_planned;
	int			candidates_rejected;
	int			planning_errors;

	/* First planning error seen, if any. */
	char	   *first_error;
} tpv_result;

extern void tpv_enumerate_init(void);
extern void tpv_check_init(void);
extern tpv_result *tpv_enumerate(Query *query, const char *query_string,
								 int cursor_options, ParamListInfo params,
								 int max_candidates, uint64 seed);
extern PlannedStmt *tpv_plan_with_advice(Query *query,
										 const char *query_string,
										 int cursor_options,
										 ParamListInfo params,
										 const char *advice);

#endif
