/*-------------------------------------------------------------------------
 *
 * tpv_enumerate.c
 *	  enumerate the plans pg_plan_advice can force for a query
 *
 * We plan the query once without advice while hooks record every choice
 * the planner considers: the base relations and their possible scans, and
 * every way of splitting each join relation into an outer and an inner
 * side, and each GROUP BY with the places a partial aggregate could go
 * below it. Single-choice advice probes then drop the choices pg_plan_advice
 * cannot enforce. The remaining choices combine into candidate advice
 * strings, and each candidate is planned. A candidate whose feedback is
 * clean yields a variant, named by the advice pg_plan_advice generates from
 * the resulting plan.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 *	  src/test/modules/test_plan_variants/tpv_enumerate.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/xact.h"
#include "common/hashfn.h"
#include "common/pg_prng.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "nodes/pathnodes.h"
#include "optimizer/optimizer.h"
#include "optimizer/paths.h"
#include "optimizer/planner.h"
#include "parser/parsetree.h"
#include "pg_plan_advice.h"
#include "pgpa_identifier.h"
#include "test_plan_variants.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/resowner.h"

/* A base relation and the scans that can be forced on it. */
typedef struct tpv_leaf
{
	Index		rti;
	char	   *ident;
	List	   *scan_options;	/* candidate scan items, before probing */
	List	   *scans;			/* scan items that probed clean */
} tpv_leaf;

typedef struct tpv_split
{
	Bitmapset  *outer;
	Bitmapset  *inner;
} tpv_split;

typedef struct tpv_joinrel
{
	Bitmapset  *relids;
	List	   *splits;			/* tpv_split */
	double		count;			/* number of join trees; < 0 until computed */
} tpv_joinrel;

/* Join methods that can put a given set of relations on the inner side. */
typedef struct tpv_inner
{
	Bitmapset  *relids;
	List	   *methods;		/* advice tags, const char * */
} tpv_inner;

/*
 * A choice among advice strings, e.g. semijoin uniqueness. Each item may
 * hold several advice items.
 */
typedef struct tpv_choice
{
	List	   *items;			/* char *, each probed clean */
} tpv_choice;

/*
 * A GROUP BY over a set of relations, and whether the planner put a
 * partial (eager) aggregate anywhere below it.
 */
typedef struct tpv_grouping
{
	Bitmapset  *relids;
	bool		eager_built;
} tpv_grouping;

/*
 * Everything recorded for one query level. Each subquery that is planned
 * separately has its own PlannerInfo, plan_name and join problem.
 */
typedef struct tpv_level
{
	char	   *plan_name;
	List	   *leaves;			/* tpv_leaf */
	List	   *joinrels;		/* tpv_joinrel */
	List	   *inners;			/* tpv_inner */
	List	   *sj_unique;		/* Bitmapset *, semijoin sides made unique */
	List	   *partitionwise;	/* Bitmapset *, two-relation joins */
	List	   *groupings;		/* tpv_grouping */
	List	   *problems;		/* Bitmapset *, maximal relation sets */
} tpv_level;

/* One independent dimension of the candidate space. */
typedef struct tpv_dim
{
	tpv_level  *level;
	Bitmapset  *problem;		/* set for a join problem */
	tpv_choice *choice;			/* set for a choice among advice strings */
	double		count;
} tpv_dim;

typedef struct tpv_ctx
{
	Query	   *query;
	const char *query_string;
	int			cursor_options;
	ParamListInfo params;
	bool		random;
	pg_prng_state prng;
	MemoryContext scratch;		/* reset after every planning call */
} tpv_ctx;

typedef struct tpv_outcome
{
	bool		ok;				/* planning finished without error */
	bool		clean;			/* every advice item matched and held */
	char	   *generated;
	double		total_cost;
	char	   *error;
} tpv_outcome;

typedef struct tpv_hash_entry
{
	uint64		key;
} tpv_hash_entry;

static const char *const agg_strategy_tags[] = {"HASH_AGG", "GROUP_AGG"};

static const char *const join_method_tags[] = {
	"NESTED_LOOP_PLAIN",
	"NESTED_LOOP_MATERIALIZE",
	"NESTED_LOOP_MEMOIZE",
	"MERGE_JOIN_PLAIN",
	"MERGE_JOIN_MATERIALIZE",
	"HASH_JOIN",
};

/* Recording state for the planning pass that collects the choices. */
static List *recording_levels = NIL;
static bool recording = false;
static PlannerGlobal *recording_glob = NULL;
static MemoryContext recording_cxt = NULL;

static planner_setup_hook_type prev_planner_setup = NULL;
static set_rel_pathlist_hook_type prev_set_rel_pathlist = NULL;
static join_path_setup_hook_type prev_join_path_setup = NULL;
static create_upper_paths_hook_type prev_create_upper_paths = NULL;

static const char *(*identifier_string_fn) (const pgpa_identifier *rid);
static void (*identifier_by_rti_fn) (PlannerInfo *root, Index rti,
									 pgpa_identifier *rid);

static void tpv_planner_setup(PlannerGlobal *glob, Query *parse,
							  const char *query_string, int cursorOptions,
							  double *tuple_fraction, ExplainState *es);
static void tpv_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel,
								 Index rti, RangeTblEntry *rte);
static void tpv_join_path_setup(PlannerInfo *root, RelOptInfo *joinrel,
								RelOptInfo *outerrel, RelOptInfo *innerrel,
								JoinType jointype, JoinPathExtraData *extra);
static void tpv_create_upper_paths(PlannerInfo *root,
								   UpperRelationKind stage,
								   RelOptInfo *input_rel,
								   RelOptInfo *output_rel, void *extra);

/*
 * Load pg_plan_advice and install the recording hooks.
 */
void
tpv_enumerate_init(void)
{
	identifier_string_fn =
		load_external_function("pg_plan_advice", "pgpa_identifier_string",
							   true, NULL);
	identifier_by_rti_fn =
		load_external_function("pg_plan_advice",
							   "pgpa_compute_identifier_by_rti", true, NULL);

	prev_planner_setup = planner_setup_hook;
	planner_setup_hook = tpv_planner_setup;
	prev_set_rel_pathlist = set_rel_pathlist_hook;
	set_rel_pathlist_hook = tpv_set_rel_pathlist;
	prev_join_path_setup = join_path_setup_hook;
	join_path_setup_hook = tpv_join_path_setup;
	prev_create_upper_paths = create_upper_paths_hook;
	create_upper_paths_hook = tpv_create_upper_paths;
}

/*
 * The first planner invocation after recording starts is the one we want.
 * Planning can run other queries (constant folding may execute a SQL
 * function), and those must not add to the record.
 */
static void
tpv_planner_setup(PlannerGlobal *glob, Query *parse, const char *query_string,
				  int cursorOptions, double *tuple_fraction, ExplainState *es)
{
	if (recording && recording_glob == NULL)
		recording_glob = glob;

	if (prev_planner_setup)
		(*prev_planner_setup) (glob, parse, query_string, cursorOptions,
							   tuple_fraction, es);
}

static bool
recording_this(PlannerInfo *root)
{
	return recording && root->glob == recording_glob;
}

static tpv_level *
get_level(List **levels, const char *plan_name)
{
	tpv_level  *level;

	foreach_ptr(tpv_level, l, *levels)
	{
		if (strings_equal_or_both_null(l->plan_name, plan_name))
			return l;
	}

	level = palloc0_object(tpv_level);
	level->plan_name = plan_name ? pstrdup(plan_name) : NULL;
	*levels = lappend(*levels, level);
	return level;
}

static tpv_leaf *
find_leaf(tpv_level *level, Index rti)
{
	foreach_ptr(tpv_leaf, leaf, level->leaves)
	{
		if (leaf->rti == rti)
			return leaf;
	}
	return NULL;
}

static tpv_joinrel *
find_joinrel(tpv_level *level, Bitmapset *relids)
{
	foreach_ptr(tpv_joinrel, jr, level->joinrels)
	{
		if (bms_equal(jr->relids, relids))
			return jr;
	}
	return NULL;
}

static tpv_inner *
find_inner(tpv_level *level, Bitmapset *relids)
{
	foreach_ptr(tpv_inner, inner, level->inners)
	{
		if (bms_equal(inner->relids, relids))
			return inner;
	}
	return NULL;
}

static List *
add_relids_once(List *list, Bitmapset *relids)
{
	foreach_node(Bitmapset, existing, list)
	{
		if (bms_equal(existing, relids))
			return list;
	}
	return lappend(list, relids);
}

/*
 * Advice names relations, never outer joins, so drop RTE_JOIN members.
 */
static Bitmapset *
base_relids(PlannerInfo *root, Relids relids)
{
	Bitmapset  *result = NULL;
	int			rti = -1;

	while ((rti = bms_next_member(relids, rti)) >= 0)
	{
		if (rt_fetch(rti, root->parse->rtable)->rtekind != RTE_JOIN)
			result = bms_add_member(result, rti);
	}
	return result;
}

/*
 * Record a base relation and the scans that might be forced on it. The
 * list is deliberately generous; probing removes what cannot be forced.
 *
 * We use set_rel_pathlist rather than build_simple_rel because relations
 * removed by join removal never get this far, and advice naming them would
 * never match.
 */
static void
tpv_set_rel_pathlist(PlannerInfo *root, RelOptInfo *rel, Index rti,
					 RangeTblEntry *rte)
{
	MemoryContext oldcxt;
	tpv_level  *level;
	tpv_leaf   *leaf;
	pgpa_identifier rid;

	if (prev_set_rel_pathlist)
		(*prev_set_rel_pathlist) (root, rel, rti, rte);

	if (!recording_this(root) || rel->reloptkind != RELOPT_BASEREL)
		return;

	oldcxt = MemoryContextSwitchTo(recording_cxt);
	level = get_level(&recording_levels, root->plan_name);
	if (find_leaf(level, rti) == NULL)
	{
		leaf = palloc0_object(tpv_leaf);
		leaf->rti = rti;
		(*identifier_by_rti_fn) (root, rti, &rid);
		leaf->ident = pstrdup((*identifier_string_fn) (&rid));

		/*
		 * Only plain tables are scanned in more than one way. A table with
		 * inheritance children is scanned through its children, and those are
		 * left to the planner.
		 */
		if (rte->rtekind == RTE_RELATION && !rte->inh && !IS_DUMMY_REL(rel))
		{
			leaf->scan_options =
				lappend(leaf->scan_options,
						psprintf("SEQ_SCAN(%s)", leaf->ident));
			leaf->scan_options =
				lappend(leaf->scan_options,
						psprintf("BITMAP_HEAP_SCAN(%s)", leaf->ident));
			leaf->scan_options =
				lappend(leaf->scan_options,
						psprintf("TID_SCAN(%s)", leaf->ident));
			foreach_node(IndexOptInfo, index, rel->indexlist)
			{
				char	   *name;

				name = quote_qualified_identifier(get_namespace_name_or_temp(get_rel_namespace(index->indexoid)),
												  get_rel_name(index->indexoid));
				leaf->scan_options =
					lappend(leaf->scan_options,
							psprintf("INDEX_SCAN(%s %s)", leaf->ident, name));
				leaf->scan_options =
					lappend(leaf->scan_options,
							psprintf("INDEX_ONLY_SCAN(%s %s)",
									 leaf->ident, name));
			}
		}
		level->leaves = lappend(level->leaves, leaf);
	}
	MemoryContextSwitchTo(oldcxt);
}

/*
 * Record one way of building a join relation. The planner calls this for
 * both orientations of every split it considers, so the splits recorded
 * for a join relation are exactly the join trees the planner can build.
 */
static void
tpv_join_path_setup(PlannerInfo *root, RelOptInfo *joinrel,
					RelOptInfo *outerrel, RelOptInfo *innerrel,
					JoinType jointype, JoinPathExtraData *extra)
{
	MemoryContext oldcxt;
	tpv_level  *level;
	tpv_joinrel *jr;
	Bitmapset  *relids;
	Bitmapset  *outer;
	Bitmapset  *inner;
	bool		found = false;

	if (prev_join_path_setup)
		(*prev_join_path_setup) (root, joinrel, outerrel, innerrel,
								 jointype, extra);

	/* Joins between partitions are left to the planner. */
	if (!recording_this(root) || joinrel->reloptkind != RELOPT_JOINREL)
		return;

	oldcxt = MemoryContextSwitchTo(recording_cxt);
	level = get_level(&recording_levels, root->plan_name);
	relids = base_relids(root, joinrel->relids);
	outer = base_relids(root, outerrel->relids);
	inner = base_relids(root, innerrel->relids);

	jr = find_joinrel(level, relids);
	if (jr == NULL)
	{
		jr = palloc0_object(tpv_joinrel);
		jr->relids = relids;
		jr->count = -1;
		level->joinrels = lappend(level->joinrels, jr);
	}
	foreach_ptr(tpv_split, split, jr->splits)
	{
		if (bms_equal(split->outer, outer) && bms_equal(split->inner, inner))
			found = true;
	}
	if (!found)
	{
		tpv_split  *split = palloc0_object(tpv_split);

		split->outer = outer;
		split->inner = inner;
		jr->splits = lappend(jr->splits, split);
	}

	/* Semijoin uniqueness is named by the side that would be made unique. */
	if (jointype == JOIN_UNIQUE_OUTER)
		level->sj_unique = add_relids_once(level->sj_unique, outer);
	else if (jointype == JOIN_UNIQUE_INNER)
		level->sj_unique = add_relids_once(level->sj_unique, inner);

	if (joinrel->consider_partitionwise_join && joinrel->part_scheme != NULL &&
		bms_num_members(relids) == 2)
		level->partitionwise = add_relids_once(level->partitionwise, relids);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * Record a GROUP BY: the relations it groups, and whether the planner
 * built a grouped relation, one carrying a partial aggregate, anywhere
 * below it.
 *
 * DISTINCT is left out: a sorted DISTINCT is a Unique node, which advice
 * doesn't name.
 */
static void
tpv_create_upper_paths(PlannerInfo *root, UpperRelationKind stage,
					   RelOptInfo *input_rel, RelOptInfo *output_rel,
					   void *extra)
{
	MemoryContext oldcxt;
	tpv_level  *level;
	tpv_grouping *g;
	List	   *rels = NIL;

	if (prev_create_upper_paths)
		(*prev_create_upper_paths) (root, stage, input_rel, output_rel,
									extra);

	if (!recording_this(root) || stage != UPPERREL_GROUP_AGG ||
		(root->parse->groupClause == NIL &&
		 root->parse->groupingSets == NIL))
		return;

	oldcxt = MemoryContextSwitchTo(recording_cxt);
	level = get_level(&recording_levels, root->plan_name);
	g = palloc0_object(tpv_grouping);
	g->relids = base_relids(root, input_rel->relids);

	for (int i = 1; i < root->simple_rel_array_size; i++)
	{
		if (root->simple_rel_array[i] != NULL)
			rels = lappend(rels, root->simple_rel_array[i]);
	}
	rels = list_concat(rels, root->join_rel_list);
	foreach_node(RelOptInfo, rel, rels)
	{
		RelOptInfo *grouped = rel->grouped_rel;

		if (grouped != NULL && !IS_DUMMY_REL(grouped) &&
			grouped->pathlist != NIL)
			g->eager_built = true;
	}
	level->groupings = lappend(level->groupings, g);
	MemoryContextSwitchTo(oldcxt);
}

/*
 * Plan with the given advice inside a subtransaction, so an error in one
 * candidate is recorded rather than propagated. Query cancel still
 * propagates.
 */
static PlannedStmt *
plan_advised(tpv_ctx *ctx, const char *advice, tpv_outcome *out)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	PlannedStmt *result = NULL;

	memset(out, 0, sizeof(tpv_outcome));
	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);

	PG_TRY();
	{
		int			nestlevel = NewGUCNestLevel();
		PlannedStmt *pstmt;
		DefElem    *pgpa_state = NULL;

		/*
		 * Parallel plans are out of scope for now. Partitionwise joins must
		 * be enabled for advice to be able to force them, and GEQO would make
		 * the recorded choices random.
		 */
		set_config_option("pg_plan_advice.advice", advice,
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("pg_plan_advice.always_store_advice_details", "true",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("pg_plan_advice.feedback_warnings", "false",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("max_parallel_workers_per_gather", "0",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("enable_partitionwise_join", "on",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("geqo", "off",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);

		/*
		 * Planning can evaluate functions that print notices and can probe
		 * indexes for column ranges; neither may show up in what the
		 * regression suite compares (client output, scan counts).
		 */
		set_config_option("client_min_messages", "error",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);
		set_config_option("track_counts", "off",
						  PGC_SUSET, PGC_S_SESSION, GUC_ACTION_SAVE, true, 0,
						  false);

		/* The planner scribbles on its input. */
		pstmt = planner(copyObject(ctx->query), ctx->query_string,
						ctx->cursor_options, ctx->params, NULL);
		AtEOXact_GUC(false, nestlevel);

		foreach_node(DefElem, item, pstmt->extension_state)
		{
			if (strcmp(item->defname, "pg_plan_advice") == 0)
				pgpa_state = item;
		}
		if (pgpa_state == NULL)
			elog(ERROR, "extension state for pg_plan_advice not found");

		out->clean = true;
		out->generated = "";
		foreach_node(DefElem, item, (List *) pgpa_state->arg)
		{
			if (strcmp(item->defname, "advice_string") == 0)
				out->generated = strVal(item->arg);
			else if (strcmp(item->defname, "feedback") == 0)
			{
				foreach_node(DefElem, fb, (List *) item->arg)
				{
					int			flags = intVal(fb->arg);

					if ((flags & PGPA_FB_MATCH_FULL) == 0 ||
						(flags & (PGPA_FB_INAPPLICABLE | PGPA_FB_CONFLICTING |
								  PGPA_FB_FAILED)) != 0)
						out->clean = false;
				}
			}
		}
		out->total_cost = pstmt->planTree->total_cost;
		out->ok = true;
		result = pstmt;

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

		if (edata->sqlerrcode == ERRCODE_QUERY_CANCELED)
			ReThrowError(edata);
		out->error = edata->message;
	}
	PG_END_TRY();

	return result;
}

/*
 * Plan a query under the given advice, with the same settings the
 * enumerator uses. Errors propagate.
 */
PlannedStmt *
tpv_plan_with_advice(Query *query, const char *query_string,
					 int cursor_options, ParamListInfo params,
					 const char *advice)
{
	tpv_ctx		ctx = {0};
	tpv_outcome out;
	PlannedStmt *pstmt;

	ctx.query = query;
	ctx.query_string = query_string;
	ctx.cursor_options = cursor_options;
	ctx.params = params;
	pstmt = plan_advised(&ctx, advice, &out);
	if (!out.ok)
		ereport(ERROR, (errmsg("planning with advice failed: %s", out.error),
						errdetail("Advice: %s", advice)));
	return pstmt;
}

/*
 * Plan in the scratch context and keep only the strings, copied into the
 * caller's context. A plan tree per candidate would otherwise pile up.
 */
static void
plan_scratch(tpv_ctx *ctx, const char *advice, tpv_outcome *out)
{
	MemoryContext oldcxt = MemoryContextSwitchTo(ctx->scratch);

	plan_advised(ctx, advice, out);
	MemoryContextSwitchTo(oldcxt);
	if (out->generated != NULL)
		out->generated = pstrdup(out->generated);
	if (out->error != NULL)
		out->error = pstrdup(out->error);
	MemoryContextReset(ctx->scratch);
}

static bool
probe(tpv_ctx *ctx, const char *advice)
{
	tpv_outcome out;

	plan_scratch(ctx, advice, &out);
	return out.ok && out.clean;
}

/*
 * The advice target for a set of relations: one identifier, or a
 * parenthesized list of them.
 */
static char *
relids_target(tpv_level *level, Bitmapset *relids)
{
	StringInfoData buf;
	int			rti = -1;
	bool		first = true;

	if (bms_membership(relids) == BMS_SINGLETON)
		return find_leaf(level, bms_singleton_member(relids))->ident;

	initStringInfo(&buf);
	appendStringInfoChar(&buf, '(');
	while ((rti = bms_next_member(relids, rti)) >= 0)
	{
		if (!first)
			appendStringInfoChar(&buf, ' ');
		appendStringInfoString(&buf, find_leaf(level, rti)->ident);
		first = false;
	}
	appendStringInfoChar(&buf, ')');
	return buf.data;
}

/* Every member must be a recorded base relation, or we can't name it. */
static bool
relids_known(tpv_level *level, Bitmapset *relids)
{
	int			rti = -1;

	while ((rti = bms_next_member(relids, rti)) >= 0)
	{
		if (find_leaf(level, rti) == NULL)
			return false;
	}
	return !bms_is_empty(relids);
}

/*
 * Advice for a partial aggregate on the relations at, below a GROUP BY of
 * the relations grouped.  The planner puts one on the first relation set it
 * meets where groups are big enough, which may lie outside at, so eager
 * aggregation is turned off on the grouped relations outside at.
 */
static char *
eager_item(tpv_level *level, Bitmapset *at, Bitmapset *grouped)
{
	Bitmapset  *others = bms_difference(grouped, at);
	char	   *item = psprintf("EAGER_AGG(%s)", relids_target(level, at));

	if (bms_is_empty(others))
		return item;
	if (bms_membership(others) == BMS_SINGLETON)
		return psprintf("%s NO_EAGER_AGG(%s)", item,
						relids_target(level, others));
	return psprintf("%s NO_EAGER_AGG%s", item, relids_target(level, others));
}

/*
 * Keep the items that probe clean, and the choice if two or more remain.
 */
static void
add_choice(tpv_ctx *ctx, List **choices, List *items)
{
	tpv_choice *c = palloc0_object(tpv_choice);

	foreach_ptr(char, item, items)
	{
		if (probe(ctx, item))
			c->items = lappend(c->items, item);
	}
	if (list_length(c->items) >= 2)
		*choices = lappend(*choices, c);
}

/*
 * Drop the choices advice cannot force. A join method probed with only
 * the inner side named fails only when no outer side allows it, so this
 * keeps every method that some join tree can use.
 */
static void
probe_level(tpv_ctx *ctx, tpv_level *level, List **choices)
{
	foreach_ptr(tpv_leaf, leaf, level->leaves)
	{
		foreach_ptr(char, option, leaf->scan_options)
		{
			if (probe(ctx, option))
				leaf->scans = lappend(leaf->scans, option);
		}
	}

	foreach_ptr(tpv_joinrel, jr, level->joinrels)
	{
		foreach_ptr(tpv_split, split, jr->splits)
		{
			tpv_inner  *inner;

			if (!relids_known(level, split->inner) ||
				find_inner(level, split->inner) != NULL)
				continue;
			inner = palloc0_object(tpv_inner);
			inner->relids = split->inner;
			for (int i = 0; i < lengthof(join_method_tags); i++)
			{
				char	   *advice = psprintf("%s(%s)", join_method_tags[i],
											  relids_target(level,
															split->inner));

				if (probe(ctx, advice))
					inner->methods = lappend(inner->methods,
											 (void *) join_method_tags[i]);
			}
			level->inners = lappend(level->inners, inner);
		}
	}

	/*
	 * A semijoin side made unique is deduplicated by hashing or by sorting;
	 * fall back to uniqueness alone if neither can be forced.
	 */
	foreach_node(Bitmapset, relids, level->sj_unique)
	{
		char	   *target;
		List	   *items;

		if (!relids_known(level, relids))
			continue;
		target = relids_target(level, relids);
		items = list_make1(psprintf("SEMIJOIN_NON_UNIQUE(%s)", target));
		for (int i = 0; i < lengthof(agg_strategy_tags); i++)
		{
			char	   *item = psprintf("SEMIJOIN_UNIQUE(%s) %s(%s)",
										target, agg_strategy_tags[i], target);

			if (probe(ctx, item))
				items = lappend(items, item);
		}
		if (list_length(items) == 1)
			items = lappend(items, psprintf("SEMIJOIN_UNIQUE(%s)", target));
		add_choice(ctx, choices, items);
	}
	foreach_node(Bitmapset, relids, level->partitionwise)
	{
		int			a = bms_next_member(relids, -1);
		int			c = bms_next_member(relids, a);

		if (!relids_known(level, relids))
			continue;
		add_choice(ctx, choices,
				   list_make2(psprintf("PARTITIONWISE(%s)",
									   relids_target(level, relids)),
							  psprintf("PARTITIONWISE(%s %s)",
									   find_leaf(level, a)->ident,
									   find_leaf(level, c)->ident)));
	}

	/*
	 * A GROUP BY hashes or sorts.  Where the planner built a partial
	 * aggregate, it goes nowhere, or on any base relation or join below the
	 * GROUP BY.  The planner itself builds one only at the lowest level where
	 * groups are big enough, and at the first such level it meets, so most of
	 * these hold only once EAGER_AGG has turned it off below; probing drops
	 * the levels it won't build even then.
	 */
	foreach_ptr(tpv_grouping, g, level->groupings)
	{
		char	   *target;
		List	   *eager;

		if (!relids_known(level, g->relids))
			continue;
		target = relids_target(level, g->relids);
		add_choice(ctx, choices,
				   list_make2(psprintf("HASH_AGG(%s)", target),
							  psprintf("GROUP_AGG(%s)", target)));
		if (!g->eager_built)
			continue;

		/* NO_EAGER_AGG takes a list of relations, never a join target. */
		if (bms_membership(g->relids) == BMS_SINGLETON)
			eager = list_make1(psprintf("NO_EAGER_AGG(%s)", target));
		else
			eager = list_make1(psprintf("NO_EAGER_AGG%s", target));
		foreach_ptr(tpv_leaf, leaf, level->leaves)
		{
			if (bms_is_member(leaf->rti, g->relids) &&
				bms_membership(g->relids) == BMS_MULTIPLE)
				eager = lappend(eager,
								eager_item(level, bms_make_singleton(leaf->rti),
										   g->relids));
		}
		foreach_ptr(tpv_joinrel, jr, level->joinrels)
		{
			/* A partial aggregate over all of them isn't eager. */
			if (bms_is_subset(jr->relids, g->relids) &&
				!bms_equal(jr->relids, g->relids) &&
				relids_known(level, jr->relids))
				eager = lappend(eager, eager_item(level, jr->relids,
												  g->relids));
		}
		add_choice(ctx, choices, eager);
	}
}

static double
relids_count(tpv_level *level, Bitmapset *relids)
{
	tpv_joinrel *jr;

	if (bms_membership(relids) == BMS_SINGLETON)
	{
		tpv_leaf   *leaf = find_leaf(level, bms_singleton_member(relids));

		if (leaf == NULL)
			return 0;
		return Max(list_length(leaf->scans), 1);
	}

	jr = find_joinrel(level, relids);
	if (jr == NULL)
		return 0;
	if (jr->count < 0)
	{
		jr->count = 0;
		foreach_ptr(tpv_split, split, jr->splits)
		{
			tpv_inner  *inner = find_inner(level, split->inner);

			if (inner == NULL)
				continue;
			jr->count += relids_count(level, split->outer) *
				relids_count(level, split->inner) *
				list_length(inner->methods);
		}
	}
	return jr->count;
}

/*
 * The join problems of a level are its maximal relation sets: the largest
 * join relations, plus base relations that no join relation contains.
 */
static void
find_problems(tpv_level *level)
{
	List	   *sets = NIL;

	foreach_ptr(tpv_joinrel, jr, level->joinrels)
		sets = lappend(sets, jr->relids);
	foreach_ptr(tpv_leaf, leaf, level->leaves)
		sets = lappend(sets, bms_make_singleton(leaf->rti));

	foreach_node(Bitmapset, s, sets)
	{
		bool		maximal = true;

		foreach_node(Bitmapset, other, sets)
		{
			if (bms_is_subset(s, other) && !bms_equal(s, other))
				maximal = false;
		}
		if (maximal && relids_known(level, s))
			level->problems = add_relids_once(level->problems, s);
	}
}

/*
 * Choose an index below n: the next digit of *k when enumerating
 * exhaustively, a random one otherwise.
 */
static double
choose(tpv_ctx *ctx, double *k, double n)
{
	double		r;

	if (ctx->random)
		return Min(floor(pg_prng_double(&ctx->prng) * n), n - 1);
	r = fmod(*k, n);
	*k = floor(*k / n);
	return r;
}

/*
 * Write join tree number k of the given relation set: its JOIN_ORDER list
 * into order, and its join method and scan items into items. In random
 * mode k is ignored and every tree is equally likely.
 */
static void
decode_tree(tpv_ctx *ctx, tpv_level *level, Bitmapset *relids, double k,
			StringInfo order, StringInfo items)
{
	tpv_joinrel *jr;
	double		total;

	if (bms_membership(relids) == BMS_SINGLETON)
	{
		tpv_leaf   *leaf = find_leaf(level, bms_singleton_member(relids));

		appendStringInfoString(order, leaf->ident);
		if (leaf->scans != NIL)
		{
			int			i = (int) choose(ctx, &k, list_length(leaf->scans));

			appendStringInfo(items, " %s", (char *) list_nth(leaf->scans, i));
		}
		return;
	}

	jr = find_joinrel(level, relids);
	total = relids_count(level, relids);
	if (ctx->random)
		k = Min(floor(pg_prng_double(&ctx->prng) * total), total - 1);

	foreach_ptr(tpv_split, split, jr->splits)
	{
		tpv_inner  *inner = find_inner(level, split->inner);
		double		nouter;
		double		ninner;
		double		block;
		double		kouter;
		double		kinner;
		int			m;

		if (inner == NULL)
			continue;
		nouter = relids_count(level, split->outer);
		ninner = relids_count(level, split->inner);
		block = nouter * ninner * list_length(inner->methods);
		if (block == 0)
			continue;
		if (k >= block)
		{
			k -= block;
			continue;
		}

		m = (int) choose(ctx, &k, list_length(inner->methods));
		kouter = choose(ctx, &k, nouter);
		kinner = choose(ctx, &k, ninner);

		/*
		 * JOIN_ORDER lists the outer side flattened, then the inner side,
		 * parenthesized if it is itself a join.
		 */
		decode_tree(ctx, level, split->outer, kouter, order, items);
		appendStringInfoChar(order, ' ');
		if (bms_membership(split->inner) == BMS_SINGLETON)
			decode_tree(ctx, level, split->inner, kinner, order, items);
		else
		{
			appendStringInfoChar(order, '(');
			decode_tree(ctx, level, split->inner, kinner, order, items);
			appendStringInfoChar(order, ')');
		}
		appendStringInfo(items, " %s(%s)",
						 (char *) list_nth(inner->methods, m),
						 relids_target(level, split->inner));
		return;
	}
	elog(ERROR, "join tree index out of range");
}

static void
decode_dim(tpv_ctx *ctx, tpv_dim *dim, double k, StringInfo advice)
{
	StringInfoData order;
	StringInfoData items;

	if (dim->choice != NULL)
	{
		int			i = (int) choose(ctx, &k, list_length(dim->choice->items));

		appendStringInfo(advice, " %s",
						 (char *) list_nth(dim->choice->items, i));
		return;
	}

	initStringInfo(&order);
	initStringInfo(&items);
	decode_tree(ctx, dim->level, dim->problem, k, &order, &items);
	if (bms_membership(dim->problem) == BMS_MULTIPLE)
		appendStringInfo(advice, " JOIN_ORDER(%s)", order.data);
	appendStringInfoString(advice, items.data);
}

/* Returns true if the string was not seen before, and remembers it. */
static bool
remember(HTAB *seen, const char *s)
{
	uint64		key = hash_bytes_extended((const unsigned char *) s,
										  strlen(s), 0);
	bool		found;

	hash_search(seen, &key, HASH_ENTER, &found);
	return !found;
}

static HTAB *
make_seen(const char *name)
{
	HASHCTL		ctl;

	ctl.keysize = sizeof(uint64);
	ctl.entrysize = sizeof(tpv_hash_entry);
	ctl.hcxt = CurrentMemoryContext;
	return hash_create(name, 256, &ctl, HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);
}

static void
add_variant(tpv_ctx *ctx, tpv_result *result, HTAB *seen, tpv_outcome *out)
{
	tpv_variant *v;
	tpv_outcome again;

	if (!remember(seen, out->generated))
		return;

	v = palloc0_object(tpv_variant);
	v->advice = out->generated;
	v->total_cost = out->total_cost;
	plan_scratch(ctx, out->generated, &again);
	v->roundtrip_ok = again.ok && again.clean &&
		strcmp(again.generated, out->generated) == 0;
	if (!again.ok)
		v->roundtrip_detail = psprintf("planning with it failed: %s",
									   again.error);
	else
		v->roundtrip_detail = psprintf("feedback %s, advice back:\n%s",
									   again.clean ? "clean" : "not clean",
									   again.generated ? again.generated : "");
	result->variants = lappend(result->variants, v);
}

tpv_result *
tpv_enumerate(Query *query, const char *query_string, int cursor_options,
			  ParamListInfo params, int max_candidates, uint64 seed)
{
	tpv_ctx		ctx = {0};
	tpv_result *result = palloc0_object(tpv_result);
	tpv_outcome out;
	List	   *levels;
	List	   *choices = NIL;
	List	   *dims = NIL;
	HTAB	   *seen_candidates = make_seen("tpv candidates");
	HTAB	   *seen_variants = make_seen("tpv variants");
	double		total = 1;
	double		ncandidates;

	ctx.query = query;
	ctx.query_string = query_string;
	ctx.cursor_options = cursor_options;
	ctx.params = params;
	pg_prng_seed(&ctx.prng, seed);
	ctx.scratch = AllocSetContextCreate(CurrentMemoryContext,
										"tpv scratch",
										ALLOCSET_DEFAULT_SIZES);

	/* Plan once without advice, recording every choice considered. */
	recording_levels = NIL;
	recording_glob = NULL;
	recording_cxt = CurrentMemoryContext;
	recording = true;
	PG_TRY();
	{
		plan_scratch(&ctx, "", &out);
	}
	PG_FINALLY();
	{
		recording = false;
		recording_glob = NULL;
	}
	PG_END_TRY();
	levels = recording_levels;
	recording_levels = NIL;

	if (!out.ok)
	{
		result->planning_errors++;
		result->first_error = out.error;
		return result;
	}
	add_variant(&ctx, result, seen_variants, &out);

	foreach_ptr(tpv_level, level, levels)
	{
		probe_level(&ctx, level, &choices);
		find_problems(level);
		foreach_node(Bitmapset, problem, level->problems)
		{
			tpv_dim    *dim = palloc0_object(tpv_dim);

			dim->level = level;
			dim->problem = problem;
			dim->count = relids_count(level, problem);
			if (dim->count < 1)
				continue;
			dims = lappend(dims, dim);
			total *= dim->count;
		}
	}
	foreach_ptr(tpv_choice, c, choices)
	{
		tpv_dim    *dim = palloc0_object(tpv_dim);

		dim->choice = c;
		dim->count = list_length(c->items);
		dims = lappend(dims, dim);
		total *= dim->count;
	}
	result->space_size = total;

	/* Enumerate everything if it fits the budget, else sample uniformly. */
	ctx.random = total > max_candidates;
	ncandidates = ctx.random ? max_candidates : total;
	for (double i = 0; i < ncandidates; i++)
	{
		StringInfoData advice;
		double		k = i;

		CHECK_FOR_INTERRUPTS();

		initStringInfo(&advice);
		foreach_ptr(tpv_dim, dim, dims)
		{
			double		kd = ctx.random ? 0 : fmod(k, dim->count);

			if (!ctx.random)
				k = floor(k / dim->count);
			decode_dim(&ctx, dim, kd, &advice);
		}
		if (!remember(seen_candidates, advice.data))
			continue;

		result->candidates_planned++;
		plan_scratch(&ctx, advice.data, &out);
		if (!out.ok)
		{
			result->planning_errors++;
			if (result->first_error == NULL)
				result->first_error = psprintf("%s (advice: %s)",
											   out.error, advice.data);
		}
		else if (!out.clean)
			result->candidates_rejected++;
		else
			add_variant(&ctx, result, seen_variants, &out);
		pfree(advice.data);
	}

	MemoryContextDelete(ctx.scratch);
	return result;
}
