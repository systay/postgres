/*-------------------------------------------------------------------------
 *
 * tpv_check.c
 *	  run every top-level SELECT under all its plan variants and compare
 *
 * With test_plan_variants.check on, each eligible top-level SELECT is
 * checked just before it executes: we enumerate its plan variants, run
 * each one into a receiver that hashes the result, and compare. Findings
 * go to the server log only, so the client sees exactly what it would
 * without this module, and the regression suite's expected output still
 * matches.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *	  src/test/modules/test_plan_variants/tpv_check.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>

#include "access/htup_details.h"
#include "access/transam.h"
#include "access/xact.h"
#include "catalog/pg_language_d.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "common/hashfn.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "optimizer/planner.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "tcop/dest.h"
#include "test_plan_variants.h"
#include "utils/formatting.h"
#include "utils/guc.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/timeout.h"

/* Why a query was not checked. */
typedef enum tpv_skip
{
	TPV_SKIP_NONE = 0,
	TPV_SKIP_VOLATILE,			/* volatile functions anywhere */
	TPV_SKIP_ROW_MARKS,			/* FOR UPDATE / FOR SHARE */
	TPV_SKIP_WRITES,			/* data-modifying CTE */
	TPV_SKIP_TABLESAMPLE,		/* TABLESAMPLE without REPEATABLE */
	TPV_SKIP_NESTED_LIMIT,		/* LIMIT or DISTINCT ON below the top */
	TPV_SKIP_WINDOW,			/* window functions: order often partial */
	TPV_SKIP_ORDERED_AGG,		/* array_agg and friends without ORDER BY */
	TPV_SKIP_UNORDERED_ARRAY,	/* ARRAY(SELECT ...) without a total order */
	TPV_SKIP_NONDET_COLLATION,	/* grouping under a nondeterministic collation */
	TPV_SKIP_SERIALIZABLE,		/* variants would add predicate locks */
	TPV_SKIP_STORAGE,			/* inspects how a value is stored */
	TPV_SKIP_CACHED_PLANS,		/* calls a function that keeps its plans */
	TPV_NUM_SKIPS
} tpv_skip;

static const char *const skip_names[] = {
	"none", "volatile", "row_marks", "writes", "tablesample",
	"nested_limit", "window", "ordered_agg", "unordered_array",
	"nondet_collation", "serializable", "storage", "cached_plans",
};

/*
 * These report how a value is stored, which differs between a heap tuple
 * and an index tuple holding the same value.
 */
static const char *const storage_funcs[] = {
	"pg_column_size", "pg_column_compression", "pg_column_toast_chunk_id",
};

/* The query saved at planning time, waiting for its execution. */
typedef struct tpv_pending
{
	int			serial;			/* tag stored in the plan's extension_state */
	Query	   *query;
	char	   *query_string;
	int			cursor_options;
	ParamListInfo params;
	tpv_skip	skip;
	bool		count_only;		/* LIMIT without a total order */
} tpv_pending;

/* The order-independent fingerprint of a result. */
typedef struct tpv_hashes
{
	uint64		count;
	uint64		exact;
	uint64		rounded;		/* float columns rounded */
} tpv_hashes;

typedef struct tpv_receiver
{
	DestReceiver pub;
	MemoryContext rowcxt;
	int			natts;
	FmgrInfo   *outfuncs;
	Oid		   *types;
	tpv_hashes	h;
} tpv_receiver;

typedef struct tpv_stats
{
	int64		seen;
	int64		skipped[TPV_NUM_SKIPS];
	int64		trivial;
	int64		checked;
	int64		count_only;
	int64		variants_executed;
	int64		mismatch;
	int64		float_only;
	int64		error_divergence;
	int64		timeout;
	int64		roundtrip;
	int64		planning_error;
	int64		baseline_failed;
	int64		checker_error;
	int64		variants_tag[4];	/* variants whose advice uses agg_tags[i] */
	int64		queries_tag[4]; /* checked queries with such a variant */
	int64		queries_multi_eager;	/* ... placing eagerly two ways */
} tpv_stats;

/* Aggregation advice, counted to show how much of it the variants reach. */
static const char *const agg_tags[] = {
	"HASH_AGG", "GROUP_AGG", "EAGER_AGG", "NO_EAGER_AGG",
};

StaticAssertDecl(lengthof(agg_tags) == lengthof(((tpv_stats *) 0)->variants_tag),
				 "agg_tags and tpv_stats disagree");

static bool tpv_check_enabled = false;
static int	tpv_max_candidates = 50;
static int	tpv_seed = 0;
static int	tpv_variant_timeout = 0;

static planner_hook_type prev_planner = NULL;
static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;

static int	nesting_level = 0;
static int	planner_depth = 0;
static bool in_check = false;
static tpv_pending *pending = NULL;
static tpv_pending *claimed = NULL; /* started, waiting to run to the end */
static MemoryContext claimed_cxt = NULL;
static int	next_serial = 0;
static MemoryContext pending_cxt = NULL;
static tpv_stats stats;
static bool exit_callback_registered = false;

static TimeoutId timeout_id;
static bool timeout_registered = false;
static volatile sig_atomic_t timed_out = false;

static const char *const ordered_aggs[] = {
	"array_agg", "string_agg", "json_agg", "jsonb_agg", "json_agg_strict",
	"jsonb_agg_strict", "json_object_agg", "jsonb_object_agg",
	"json_object_agg_strict", "jsonb_object_agg_strict",
	"json_object_agg_unique", "jsonb_object_agg_unique",
	"json_object_agg_unique_strict", "jsonb_object_agg_unique_strict",
	"xmlagg", "any_value",
};

static bool fully_ordered(Query *q);
static bool keeps_plans(Oid funcid, void *context);
static void count_agg_advice(tpv_result *result);

/*
 * Values that are equal under a nondeterministic collation can differ in
 * their text, and which one a group or a min() returns depends on the plan.
 */
static bool
nondeterministic(Oid collid)
{
	return OidIsValid(collid) && !get_collation_isdeterministic(collid);
}

static bool
groups_nondeterministic(Query *q, List *clauses)
{
	foreach_node(SortGroupClause, sgc, clauses)
	{
		TargetEntry *tle = get_sortgroupclause_tle(sgc, q->targetList);

		if (nondeterministic(exprCollation((Node *) tle->expr)))
			return true;
	}
	return false;
}

typedef struct scan_state
{
	int			depth;
	tpv_skip	skip;
} scan_state;

static bool
scan_walker(Node *node, scan_state *st)
{
	if (node == NULL)
		return false;

	if (IsA(node, Query))
	{
		Query	   *q = (Query *) node;
		bool		result;

		if (q->rowMarks != NIL)
			st->skip = TPV_SKIP_ROW_MARKS;
		else if (q->hasModifyingCTE || q->commandType != CMD_SELECT)
			st->skip = TPV_SKIP_WRITES;
		else if (q->hasWindowFuncs)
			st->skip = TPV_SKIP_WINDOW;
		else if (st->depth > 0 &&
				 (q->limitCount != NULL || q->limitOffset != NULL ||
				  q->hasDistinctOn))
			st->skip = TPV_SKIP_NESTED_LIMIT;
		else if (groups_nondeterministic(q, q->groupClause) ||
				 groups_nondeterministic(q, q->distinctClause))
			st->skip = TPV_SKIP_NONDET_COLLATION;
		if (st->skip != TPV_SKIP_NONE)
			return true;

		st->depth++;
		result = query_tree_walker(q, scan_walker, st,
								   QTW_EXAMINE_RTES_BEFORE);
		st->depth--;
		return result;
	}

	if (IsA(node, RangeTblEntry))
	{
		RangeTblEntry *rte = (RangeTblEntry *) node;

		if (rte->tablesample != NULL && rte->tablesample->repeatable == NULL)
		{
			st->skip = TPV_SKIP_TABLESAMPLE;
			return true;
		}
		return false;
	}

	if (IsA(node, FuncExpr))
	{
		char	   *name = get_func_name(((FuncExpr *) node)->funcid);

		for (int i = 0; name != NULL && i < lengthof(storage_funcs); i++)
		{
			if (strcmp(name, storage_funcs[i]) == 0)
			{
				st->skip = TPV_SKIP_STORAGE;
				return true;
			}
		}
	}

	/*
	 * A function in SQL or a procedural language keeps the plans of its
	 * queries across calls, and its plan cache switches to a generic plan
	 * after a number of calls.  Every variant calls it again, at planning
	 * time if its arguments are constant, so the statement's own later calls
	 * would find a different plan cache than without the variants.
	 */
	if (check_functions_in_node(node, keeps_plans, NULL))
	{
		st->skip = TPV_SKIP_CACHED_PLANS;
		return true;
	}

	/* ARRAY(SELECT ...) keeps its rows in the order the plan returns. */
	if (IsA(node, SubLink) &&
		((SubLink *) node)->subLinkType == ARRAY_SUBLINK &&
		!fully_ordered(castNode(Query, ((SubLink *) node)->subselect)))
	{
		st->skip = TPV_SKIP_UNORDERED_ARRAY;
		return true;
	}

	/* UNION, INTERSECT and EXCEPT keep one of the equal values. */
	if (IsA(node, SetOperationStmt) && !((SetOperationStmt *) node)->all)
	{
		foreach_oid(collid, ((SetOperationStmt *) node)->colCollations)
		{
			if (nondeterministic(collid))
			{
				st->skip = TPV_SKIP_NONDET_COLLATION;
				return true;
			}
		}
	}

	if (IsA(node, Aggref))
	{
		Aggref	   *agg = (Aggref *) node;
		char	   *name = get_func_name(agg->aggfnoid);

		/* These aggregates return their input order, which plans may change. */
		for (int i = 0; agg->aggorder == NIL && name != NULL &&
			 i < lengthof(ordered_aggs); i++)
		{
			if (strcmp(name, ordered_aggs[i]) == 0)
			{
				st->skip = TPV_SKIP_ORDERED_AGG;
				return true;
			}
		}

		/*
		 * A user-defined aggregate may depend on its input order as well, as
		 * one that appends to an array does, and we can't tell which do.
		 */
		if (agg->aggorder == NIL && agg->aggfnoid >= FirstNormalObjectId)
		{
			st->skip = TPV_SKIP_ORDERED_AGG;
			return true;
		}

		/* min() and max() return one of the values that compare equal. */
		if (name != NULL && nondeterministic(agg->inputcollid) &&
			(strcmp(name, "min") == 0 || strcmp(name, "max") == 0))
		{
			st->skip = TPV_SKIP_NONDET_COLLATION;
			return true;
		}
	}

	return expression_tree_walker(node, scan_walker, st);
}

/* Is the function written in a language other than C or internal? */
static bool
keeps_plans(Oid funcid, void *context)
{
	HeapTuple	tp;
	Oid			lang;

	tp = SearchSysCache1(PROCOID, ObjectIdGetDatum(funcid));
	if (!HeapTupleIsValid(tp))
		return false;
	lang = ((Form_pg_proc) GETSTRUCT(tp))->prolang;
	ReleaseSysCache(tp);
	return lang != INTERNALlanguageId && lang != ClanguageId;
}

/*
 * Rows tied under ORDER BY are identical when every output column is
 * sorted on, so the rows LIMIT keeps do not depend on the plan.
 */
static bool
fully_ordered(Query *q)
{
	foreach_node(TargetEntry, tle, q->targetList)
	{
		bool		found = false;

		if (tle->resjunk)
			continue;
		foreach_node(SortGroupClause, sgc, q->sortClause)
		{
			if (tle->ressortgroupref != 0 &&
				sgc->tleSortGroupRef == tle->ressortgroupref)
				found = true;
		}
		if (!found)
			return false;
	}
	return true;
}

static tpv_skip
classify(Query *q, bool *count_only)
{
	scan_state	st = {0};

	if (contain_volatile_functions((Node *) q))
		return TPV_SKIP_VOLATILE;
	scan_walker((Node *) q, &st);
	*count_only = (q->limitCount != NULL || q->limitOffset != NULL ||
				   q->hasDistinctOn) && !fully_ordered(q);
	return st.skip;
}

static void
tpv_receiver_startup(DestReceiver *self, int operation, TupleDesc typeinfo)
{
	tpv_receiver *r = (tpv_receiver *) self;

	r->natts = typeinfo->natts;
	r->outfuncs = palloc_array(FmgrInfo, r->natts);
	r->types = palloc_array(Oid, r->natts);
	for (int i = 0; i < r->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(typeinfo, i);
		Oid			outfunc;
		bool		isvarlena;

		r->types[i] = attr->atttypid;
		getTypeOutputInfo(attr->atttypid, &outfunc, &isvarlena);
		fmgr_info(outfunc, &r->outfuncs[i]);
	}
}

/*
 * Hash each row as text, length-prefixed per column, and add the row
 * hashes: the sum does not depend on row order.
 */
static bool
tpv_receiver_receive(TupleTableSlot *slot, DestReceiver *self)
{
	tpv_receiver *r = (tpv_receiver *) self;
	MemoryContext oldcxt = MemoryContextSwitchTo(r->rowcxt);
	StringInfoData exact;
	StringInfoData rounded;

	slot_getallattrs(slot);
	initStringInfo(&exact);
	initStringInfo(&rounded);
	for (int i = 0; i < r->natts; i++)
	{
		char	   *s;
		char	   *rs;

		if (slot->tts_isnull[i])
		{
			appendStringInfoString(&exact, "N;");
			appendStringInfoString(&rounded, "N;");
			continue;
		}
		s = OutputFunctionCall(&r->outfuncs[i], slot->tts_values[i]);
		rs = s;
		if (r->types[i] == FLOAT8OID || r->types[i] == FLOAT4OID)
		{
			double		d = r->types[i] == FLOAT8OID ?
				DatumGetFloat8(slot->tts_values[i]) :
				DatumGetFloat4(slot->tts_values[i]);

			if (isfinite(d))
				rs = psprintf("%.12g", d);
		}
		appendStringInfo(&exact, "%zu:%s;", strlen(s), s);
		appendStringInfo(&rounded, "%zu:%s;", strlen(rs), rs);
	}
	r->h.count++;
	r->h.exact += hash_bytes_extended((unsigned char *) exact.data,
									  exact.len, 0);
	r->h.rounded += hash_bytes_extended((unsigned char *) rounded.data,
										rounded.len, 0);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextReset(r->rowcxt);
	return true;
}

static void
tpv_receiver_shutdown(DestReceiver *self)
{
}

static void
tpv_receiver_destroy(DestReceiver *self)
{
}

static tpv_receiver *
make_receiver(void)
{
	tpv_receiver *r = palloc0_object(tpv_receiver);

	r->pub.receiveSlot = tpv_receiver_receive;
	r->pub.rStartup = tpv_receiver_startup;
	r->pub.rShutdown = tpv_receiver_shutdown;
	r->pub.rDestroy = tpv_receiver_destroy;
	r->pub.mydest = DestNone;
	r->rowcxt = AllocSetContextCreate(CurrentMemoryContext, "tpv row",
									  ALLOCSET_SMALL_SIZES);
	return r;
}

static void
timeout_handler(void)
{
	timed_out = true;
	InterruptPending = true;
	QueryCancelPending = true;
	SetLatch(MyLatch);
}

/*
 * A cancel that our timer requested after the variant had already finished
 * must not reach the client's statement.
 */
static void
stop_timer(void)
{
	if (tpv_variant_timeout <= 0)
		return;
	disable_timeout(timeout_id, false);
	if (timed_out)
	{
		timed_out = false;
		QueryCancelPending = false;
	}
}

typedef enum tpv_run_result
{
	TPV_RUN_OK,
	TPV_RUN_ERROR,
	TPV_RUN_TIMEOUT,
} tpv_run_result;

/*
 * Plan the query under the given advice and run it into a hashing
 * receiver, inside a subtransaction so errors and timeouts stay here.
 */
static tpv_run_result
run_variant(tpv_pending *p, const char *advice, ParamListInfo params,
			Snapshot snapshot, tpv_hashes *out, char **error)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	tpv_run_result result = TPV_RUN_OK;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);

	PG_TRY();
	{
		PlannedStmt *pstmt;
		tpv_receiver *r;
		QueryDesc  *qd;
		int			nestlevel = NewGUCNestLevel();

		/*
		 * Running a variant must not change what the regression suite
		 * compares: no notices to the client, no scan counts in pg_stat.
		 */
		set_config_option("client_min_messages", "error",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("track_counts", "off",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);

		pstmt = tpv_plan_with_advice(p->query, p->query_string,
									 p->cursor_options, p->params, advice);
		r = make_receiver();
		qd = CreateQueryDesc(pstmt, p->query_string, snapshot,
							 InvalidSnapshot, (DestReceiver *) r, params,
							 NULL, 0);
		timed_out = false;
		if (tpv_variant_timeout > 0)
			enable_timeout_after(timeout_id, tpv_variant_timeout);

		/*
		 * Bypass the executor hooks: extensions such as pg_stat_statements
		 * and auto_explain must not see the variants, or their output would
		 * change.
		 */
		standard_ExecutorStart(qd, 0);
		standard_ExecutorRun(qd, ForwardScanDirection, 0);
		standard_ExecutorFinish(qd);
		standard_ExecutorEnd(qd);
		stop_timer();
		FreeQueryDesc(qd);
		AtEOXact_GUC(false, nestlevel);
		*out = r->h;
		stats.variants_executed++;

		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;
	}
	PG_CATCH();
	{
		ErrorData  *edata;
		bool		ours;

		ours = timed_out;
		stop_timer();
		MemoryContextSwitchTo(oldcxt);
		edata = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;

		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED && !ours)
			ReThrowError(edata);
		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED)
			result = TPV_RUN_TIMEOUT;
		else
		{
			result = TPV_RUN_ERROR;
			*error = edata->message;
		}
	}
	PG_END_TRY();

	return result;
}

static void
report(const char *category, tpv_pending *p, const char *baseline,
	   const char *variant, const char *detail)
{
	ereport(LOG_SERVER_ONLY,
			(errmsg("plan_variants: %s", category),
			 errdetail_internal("test: %s\nquery: %s\nbaseline advice: %s\nvariant advice: %s\n%s",
								application_name ? application_name : "",
								p->query_string,
								baseline ? baseline : "",
								variant ? variant : "",
								detail ? detail : ""),
			 errhidestmt(true)));
}

static char *
describe(tpv_hashes *h)
{
	return psprintf("rows %" PRIu64 ", exact %016" PRIx64 ", rounded %016" PRIx64,
					h->count, h->exact, h->rounded);
}

static void
check_query(tpv_pending *p, ParamListInfo params, Snapshot snapshot)
{
	tpv_result *result;
	tpv_variant *baseline;
	tpv_hashes	base;
	char	   *error = NULL;
	uint64		seed;
	ListCell   *lc;

	seed = (uint64) tpv_seed ^
		hash_bytes_extended((unsigned char *) p->query_string,
							strlen(p->query_string), 0);
	result = tpv_enumerate(p->query, p->query_string, p->cursor_options,
						   p->params, tpv_max_candidates, seed);

	if (result->planning_errors > 0)
	{
		stats.planning_error++;
		report("planning-error", p, NULL, NULL,
			   psprintf("%d candidates failed to plan; first: %s",
						result->planning_errors, result->first_error));
	}
	foreach_ptr(tpv_variant, v, result->variants)
	{
		if (!v->roundtrip_ok)
		{
			stats.roundtrip++;
			report("roundtrip", p, NULL, v->advice, v->roundtrip_detail);
		}
	}

	if (list_length(result->variants) < 2)
	{
		stats.trivial++;
		return;
	}

	stats.checked++;
	if (p->count_only)
		stats.count_only++;
	count_agg_advice(result);

	/* The plan chosen without advice is the reference. */
	baseline = linitial(result->variants);
	if (run_variant(p, baseline->advice, params, snapshot, &base,
					&error) != TPV_RUN_OK)
	{
		stats.baseline_failed++;
		return;
	}

	for_each_from(lc, result->variants, 1)
	{
		tpv_variant *v = lfirst(lc);
		tpv_hashes	h;

		switch (run_variant(p, v->advice, params, snapshot, &h, &error))
		{
			case TPV_RUN_TIMEOUT:
				stats.timeout++;
				report("timeout", p, baseline->advice, v->advice, NULL);
				continue;
			case TPV_RUN_ERROR:
				stats.error_divergence++;
				report("error-divergence", p, baseline->advice, v->advice,
					   error);
				continue;
			case TPV_RUN_OK:
				break;
		}

		if (h.count != base.count ||
			(!p->count_only && h.rounded != base.rounded))
		{
			stats.mismatch++;
			report("mismatch", p, baseline->advice, v->advice,
				   psprintf("baseline %s\nvariant %s%s", describe(&base),
							describe(&h),
							p->count_only ? "\ncompared: row count" : ""));
		}
		else if (!p->count_only && h.exact != base.exact)
		{
			stats.float_only++;
			report("float-only", p, baseline->advice, v->advice,
				   psprintf("baseline %s\nvariant %s", describe(&base),
							describe(&h)));
		}
	}
}

/*
 * Find tag as an advice item in the advice string, not as the end of a
 * longer tag, as EAGER_AGG ends NO_EAGER_AGG. Returns where the item
 * starts, or NULL.
 */
static const char *
find_tag(const char *advice, const char *tag)
{
	size_t		len = strlen(tag);

	for (const char *c = strstr(advice, tag); c != NULL;
		 c = strstr(c + 1, tag))
	{
		if ((c == advice || !(isalnum((unsigned char) c[-1]) || c[-1] == '_')) &&
			c[len] == '(')
			return c;
	}
	return NULL;
}

/* The EAGER_AGG items of the advice, which name where partial aggregates go. */
static char *
eager_placement(const char *advice)
{
	StringInfoData buf;

	initStringInfo(&buf);
	for (const char *c = find_tag(advice, "EAGER_AGG"); c != NULL;
		 c = find_tag(c + 1, "EAGER_AGG"))
	{
		int			depth = 0;
		const char *e = c;

		do
		{
			if (*e == '(')
				depth++;
			else if (*e == ')')
				depth--;
			e++;
		} while (*e != '\0' && depth > 0);
		appendBinaryStringInfo(&buf, c, e - c);
		appendStringInfoChar(&buf, ' ');
	}
	return buf.data;
}

/*
 * Count the aggregation advice the variants of a checked query use, and
 * whether they place a partial aggregate in more than one way.
 */
static void
count_agg_advice(tpv_result *result)
{
	bool		found[lengthof(agg_tags)] = {0};
	List	   *placements = NIL;

	foreach_ptr(tpv_variant, v, result->variants)
	{
		char	   *placement;

		for (int i = 0; i < lengthof(agg_tags); i++)
		{
			if (find_tag(v->advice, agg_tags[i]) != NULL)
			{
				stats.variants_tag[i]++;
				found[i] = true;
			}
		}
		placement = eager_placement(v->advice);
		if (placement[0] != '\0' &&
			!list_member(placements, makeString(placement)))
			placements = lappend(placements, makeString(placement));
	}
	for (int i = 0; i < lengthof(agg_tags); i++)
	{
		if (found[i])
			stats.queries_tag[i]++;
	}
	if (list_length(placements) >= 2)
		stats.queries_multi_eager++;
}

static void
log_summary(int code, Datum arg)
{
	StringInfoData buf;

	if (stats.seen == 0)
		return;
	initStringInfo(&buf);
	appendStringInfo(&buf,
					 "seen=%" PRId64 " checked=%" PRId64 " trivial=%" PRId64
					 " count_only=%" PRId64 " variants_executed=%" PRId64
					 " mismatch=%" PRId64 " float_only=%" PRId64
					 " error_divergence=%" PRId64 " timeout=%" PRId64
					 " roundtrip=%" PRId64 " planning_error=%" PRId64
					 " baseline_failed=%" PRId64 " checker_error=%" PRId64,
					 stats.seen, stats.checked, stats.trivial,
					 stats.count_only, stats.variants_executed,
					 stats.mismatch, stats.float_only,
					 stats.error_divergence, stats.timeout, stats.roundtrip,
					 stats.planning_error, stats.baseline_failed,
					 stats.checker_error);
	for (int i = 1; i < TPV_NUM_SKIPS; i++)
		appendStringInfo(&buf, " skip_%s=%" PRId64,
						 skip_names[i], stats.skipped[i]);
	for (int i = 0; i < lengthof(agg_tags); i++)
	{
		char	   *name = asc_tolower(agg_tags[i], strlen(agg_tags[i]));

		appendStringInfo(&buf, " variants_%s=%" PRId64 " queries_%s=%" PRId64,
						 name, stats.variants_tag[i],
						 name, stats.queries_tag[i]);
	}
	appendStringInfo(&buf, " queries_multi_eager=%" PRId64,
					 stats.queries_multi_eager);
	ereport(LOG_SERVER_ONLY,
			(errmsg("plan_variants: summary %s", buf.data),
			 errhidestmt(true)));
}

/*
 * Save each top-level SELECT before planning, because the planner
 * modifies its input and the checker needs to plan it again.
 */
static PlannedStmt *
tpv_planner(Query *parse, const char *query_string, int cursorOptions,
			ParamListInfo boundParams, ExplainState *es)
{
	tpv_pending *p = NULL;
	PlannedStmt *result;

	/*
	 * Planning can run SQL functions, for example to fold a constant
	 * expression, and planning their bodies calls this hook again before the
	 * outer call returns. Only the outermost call is a top-level query.
	 */
	bool		top = !in_check && nesting_level == 0 && planner_depth == 0;

	/*
	 * Forget the last saved query on every top-level planning call: only the
	 * most recent plan can be the one about to run.
	 */
	if (top)
	{
		pending = NULL;
		if (pending_cxt != NULL)
			MemoryContextReset(pending_cxt);
	}

	if (tpv_check_enabled && top && es == NULL &&
		parse->commandType == CMD_SELECT && parse->utilityStmt == NULL &&
		query_string != NULL)
	{
		MemoryContext oldcxt;

		if (pending_cxt == NULL)
			pending_cxt = AllocSetContextCreate(TopMemoryContext,
												"tpv pending",
												ALLOCSET_DEFAULT_SIZES);

		oldcxt = MemoryContextSwitchTo(pending_cxt);
		p = palloc0_object(tpv_pending);
		p->query = copyObject(parse);
		p->query_string = pstrdup(query_string);
		p->cursor_options = cursorOptions;
		p->params = boundParams ? copyParamList(boundParams) : NULL;
		p->skip = classify(p->query, &p->count_only);
		MemoryContextSwitchTo(oldcxt);
	}

	planner_depth++;
	PG_TRY();
	{
		if (prev_planner)
			result = (*prev_planner) (parse, query_string, cursorOptions,
									  boundParams, es);
		else
			result = standard_planner(parse, query_string, cursorOptions,
									  boundParams, es);
	}
	PG_FINALLY();
	{
		planner_depth--;
	}
	PG_END_TRY();

	/*
	 * Tag the plan rather than remembering its address: with
	 * debug_copy_parse_plan_trees or debug_write_read_parse_plan_trees on,
	 * the executor gets a copy.
	 */
	if (p != NULL)
	{
		p->serial = ++next_serial;
		result->extension_state =
			lappend(result->extension_state,
					makeDefElem("test_plan_variants",
								(Node *) makeInteger(p->serial), -1));
		pending = p;
	}
	return result;
}

/* Does the plan carry this serial tag from tpv_planner? */
static bool
plan_has_serial(PlannedStmt *pstmt, int serial)
{
	foreach_node(DefElem, def, pstmt->extension_state)
	{
		if (strcmp(def->defname, "test_plan_variants") == 0)
			return intVal(def->arg) == serial;
	}
	return false;
}

/* Forget the claimed query, if any. */
static void
drop_claimed(void)
{
	claimed = NULL;
	if (claimed_cxt != NULL)
	{
		MemoryContextDelete(claimed_cxt);
		claimed_cxt = NULL;
	}
}

/* Run the saved query under all its plan variants and compare results. */
static void
run_check(tpv_pending *p, QueryDesc *queryDesc)
{
	if (!exit_callback_registered)
	{
		before_shmem_exit(log_summary, (Datum) 0);
		exit_callback_registered = true;
	}
	if (!timeout_registered)
	{
		timeout_id = RegisterTimeout(USER_TIMEOUT, timeout_handler);
		timeout_registered = true;
	}

	/*
	 * Under SERIALIZABLE every variant takes its own predicate locks, and
	 * rolling back the subtransaction does not release them.
	 */
	if (p->skip == TPV_SKIP_NONE && IsolationIsSerializable())
		p->skip = TPV_SKIP_SERIALIZABLE;

	stats.seen++;
	if (p->skip != TPV_SKIP_NONE)
		stats.skipped[p->skip]++;
	else
	{
		MemoryContext oldcxt = CurrentMemoryContext;
		ResourceOwner oldowner = CurrentResourceOwner;
		MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
												  "tpv check",
												  ALLOCSET_DEFAULT_SIZES);

		planner_hook_type save_planner = planner_hook;
		ExecutorStart_hook_type save_start = ExecutorStart_hook;
		ExecutorRun_hook_type save_run = ExecutorRun_hook;
		ExecutorFinish_hook_type save_finish = ExecutorFinish_hook;
		ExecutorEnd_hook_type save_end = ExecutorEnd_hook;

		/*
		 * Hide the variants from other extensions, such as pg_stat_statements
		 * counting plans and calls: not only the statement itself but also
		 * any statement it runs, like the body of a SQL function, which is
		 * planned and executed through these hooks.  Our own hooks do nothing
		 * while in_check is set.
		 */
		planner_hook = NULL;
		ExecutorStart_hook = NULL;
		ExecutorRun_hook = NULL;
		ExecutorFinish_hook = NULL;
		ExecutorEnd_hook = NULL;

		/*
		 * A failure in the checker itself must not reach the client: it would
		 * change the output the regression suite compares.
		 */
		in_check = true;
		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(cxt);
		PG_TRY();
		{
			check_query(p, queryDesc->params, queryDesc->snapshot);
			ReleaseCurrentSubTransaction();
			MemoryContextSwitchTo(oldcxt);
			CurrentResourceOwner = oldowner;
		}
		PG_CATCH();
		{
			ErrorData  *edata;

			MemoryContextSwitchTo(oldcxt);
			edata = CopyErrorData();
			FlushErrorState();
			RollbackAndReleaseCurrentSubTransaction();
			MemoryContextSwitchTo(oldcxt);
			CurrentResourceOwner = oldowner;
			in_check = false;
			planner_hook = save_planner;
			ExecutorStart_hook = save_start;
			ExecutorRun_hook = save_run;
			ExecutorFinish_hook = save_finish;
			ExecutorEnd_hook = save_end;
			if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED)
				ReThrowError(edata);
			stats.checker_error++;
			report("checker-error", p, NULL, NULL, edata->message);
		}
		PG_END_TRY();
		planner_hook = save_planner;
		ExecutorStart_hook = save_start;
		ExecutorRun_hook = save_run;
		ExecutorFinish_hook = save_finish;
		ExecutorEnd_hook = save_end;
		in_check = false;
		MemoryContextDelete(cxt);
	}
}

static void
tpv_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
	if (pending != NULL && plan_has_serial(queryDesc->plannedstmt,
										   pending->serial) &&
		queryDesc->sourceText != NULL && queryDesc->snapshot != NULL &&
		strcmp(pending->query_string, queryDesc->sourceText) == 0 &&
		!in_check && nesting_level == 0 &&
		(eflags & EXEC_FLAG_EXPLAIN_ONLY) == 0 &&
		queryDesc->instrument_options == 0)
	{
		tpv_pending *p = pending;

		pending = NULL;

		/*
		 * Check a holdable cursor now: it may be run to completion while the
		 * transaction commits, which is no place to run variants.  Anything
		 * else is checked when it first runs; see tpv_ExecutorRun.
		 */
		if ((p->cursor_options & CURSOR_OPT_HOLD) != 0)
		{
			run_check(p, queryDesc);
			MemoryContextReset(pending_cxt);
		}
		else
		{
			/* A claimed query that never ran to completion is abandoned. */
			drop_claimed();
			claimed = p;
			claimed_cxt = pending_cxt;
			pending_cxt = NULL;
		}
	}

	if (prev_ExecutorStart)
		(*prev_ExecutorStart) (queryDesc, eflags);
	else
		standard_ExecutorStart(queryDesc, eflags);
}

/*
 * Track executor nesting as auto_explain does, so queries run by
 * functions inside a statement are not taken for top-level ones.
 */
static void
tpv_ExecutorRun(QueryDesc *queryDesc, ScanDirection direction, uint64 count)
{
	tpv_pending *p = NULL;

	/*
	 * On the first run of a claimed statement, check it.  When this run
	 * fetches every row, do so after it, so that the statement runs before
	 * its variants do.  When it fetches only some rows, as a cursor does,
	 * check it before, while it has fetched none.
	 */
	if (claimed != NULL && !in_check && nesting_level == 0 &&
		plan_has_serial(queryDesc->plannedstmt, claimed->serial))
	{
		if (count == 0 && ScanDirectionIsForward(direction))
			p = claimed;
		else
		{
			run_check(claimed, queryDesc);
			drop_claimed();
		}
	}

	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorRun)
			(*prev_ExecutorRun) (queryDesc, direction, count);
		else
			standard_ExecutorRun(queryDesc, direction, count);
	}
	PG_FINALLY();
	{
		nesting_level--;
	}
	PG_END_TRY();

	if (p != NULL)
	{
		run_check(p, queryDesc);
		drop_claimed();
	}
}

static void
tpv_ExecutorFinish(QueryDesc *queryDesc)
{
	nesting_level++;
	PG_TRY();
	{
		if (prev_ExecutorFinish)
			(*prev_ExecutorFinish) (queryDesc);
		else
			standard_ExecutorFinish(queryDesc);
	}
	PG_FINALLY();
	{
		nesting_level--;
	}
	PG_END_TRY();
}

void
tpv_check_init(void)
{
	DefineCustomBoolVariable("test_plan_variants.check",
							 "Run every top-level SELECT under all its plan variants.",
							 NULL,
							 &tpv_check_enabled,
							 false,
							 PGC_SUSET,
							 0,
							 NULL, NULL, NULL);
	DefineCustomIntVariable("test_plan_variants.max_candidates",
							"Candidate advice strings planned per query.",
							NULL,
							&tpv_max_candidates,
							50, 1, INT_MAX,
							PGC_SUSET,
							0,
							NULL, NULL, NULL);
	DefineCustomIntVariable("test_plan_variants.seed",
							"Seed for sampling variants of queries with many.",
							NULL,
							&tpv_seed,
							0, 0, INT_MAX,
							PGC_SUSET,
							0,
							NULL, NULL, NULL);
	DefineCustomIntVariable("test_plan_variants.variant_timeout",
							"Time limit for running one variant; 0 means none.",
							NULL,
							&tpv_variant_timeout,
							0, 0, INT_MAX,
							PGC_SUSET,
							GUC_UNIT_MS,
							NULL, NULL, NULL);
	MarkGUCPrefixReserved("test_plan_variants");

	prev_planner = planner_hook;
	planner_hook = tpv_planner;
	prev_ExecutorStart = ExecutorStart_hook;
	ExecutorStart_hook = tpv_ExecutorStart;
	prev_ExecutorRun = ExecutorRun_hook;
	ExecutorRun_hook = tpv_ExecutorRun;
	prev_ExecutorFinish = ExecutorFinish_hook;
	ExecutorFinish_hook = tpv_ExecutorFinish;
}
