#include "postgres.h"

#include "access/relation.h"
#include "access/table.h"
#include "catalog/index.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"

#include "gevel.h"

#ifdef PG_MODULE_MAGIC_EXT
PG_MODULE_MAGIC_EXT(
	.name = "gevel",
	.version = "1.0"
);
#else
PG_MODULE_MAGIC;
#endif

typedef struct GevelVisitedEntry
{
	uint64		key;
	char		status;
} GevelVisitedEntry;

#define SH_PREFIX				gevel_vset
#define SH_ELEMENT_TYPE			GevelVisitedEntry
#define SH_KEY_TYPE				uint64
#define SH_KEY					key
#define SH_HASH_KEY(tb, key)	gevel_hash_u64(key)
#define SH_EQUAL(tb, a, b)		((a) == (b))
#define SH_SCOPE				static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

gevel_visited_hash *
gevel_visited_init(uint32 nelems)
{
	return gevel_vset_create(CurrentMemoryContext, nelems, NULL);
}

bool
gevel_visited_mark(gevel_visited_hash *set, uint64 key)
{
	bool		found;

	gevel_vset_insert(set, key, &found);
	return found;
}

void
gevel_visited_free(gevel_visited_hash *set)
{
	gevel_vset_destroy(set);
}

Datum
gevel_copy_datum(Datum val, bool typbyval, int16 typlen)
{
	if (typbyval)
		return val;
	if (typlen == -1)
		return PointerGetDatum(PG_DETOAST_DATUM_COPY(val));
	return datumCopy(val, typbyval, typlen);
}

void
gevel_extract_index_attrs(Relation index, TupleDesc outTupdesc,
						  IndexTuple ituple, int max_natts,
						  bool force_null, Datum *dvalues, bool *nulls)
{
	int			idx_natts = index->rd_att->natts;
	int			i;

	for (i = 0; i < idx_natts; i++)
	{
		bool	isnull = true;
		Datum	val = (Datum) 0;

		if (!force_null && (i + 1 <= max_natts))
			val = index_getattr(ituple, i + 1, index->rd_att, &isnull);

		if (isnull)
		{
			dvalues[i] = (Datum) 0;
			nulls[i] = true;
		}
		else
		{
			Form_pg_attribute att = INDEX_GET_ATTR(index, i);
			Form_pg_attribute out_att = TupleDescAttr(outTupdesc, i + 2);

			if (att->atttypid == CSTRINGOID && out_att->atttypid == NAMEOID)
			{
				Name		name = (Name) palloc0(NAMEDATALEN);

				namestrcpy(name, DatumGetCString(val));
				dvalues[i] = NameGetDatum(name);
			}
			else
				dvalues[i] = gevel_copy_datum(val, att->attbyval, att->attlen);
			nulls[i] = false;
		}
	}
}

text *
gevel_stringinfo_to_text(StringInfo buf)
{
	text	   *res = cstring_to_text_with_len(buf->data, buf->len);

	pfree(buf->data);
	return res;
}

ReturnSetInfo *
gevel_get_materialized_rsinfo(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;

	if (rsinfo == NULL || !IsA(rsinfo, ReturnSetInfo))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("set-valued function called in context that cannot accept a set")));
	if (!(rsinfo->allowedModes & SFRM_Materialize))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("materialize mode required, but it is not allowed in this context")));

	return rsinfo;
}

Tuplestorestate *
gevel_init_materialized_srf(ReturnSetInfo *rsinfo, TupleDesc tupdesc)
{
	MemoryContext	per_query_ctx = rsinfo->econtext->ecxt_per_query_memory;
	MemoryContext	oldcontext;
	Tuplestorestate *tupstore;

	oldcontext = MemoryContextSwitchTo(per_query_ctx);

#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(tupdesc);
#endif
	BlessTupleDesc(tupdesc);
	tupstore = tuplestore_begin_heap(rsinfo->allowedModes & SFRM_Materialize_Random,
									 false, work_mem);

	rsinfo->returnMode = SFRM_Materialize;
	rsinfo->setResult = tupstore;
	rsinfo->setDesc = tupdesc;

	MemoryContextSwitchTo(oldcontext);
	return tupstore;
}

text *
gevel_format_idx_stat(const IdxStat *info)
{
	StringInfoData out;
	int			levels = (info->numpages == 0) ? 0 : info->level + 1;

	initStringInfo(&out);
	appendStringInfo(&out,
		"Number of levels:          %d\n"
		"Number of pages:           "UINT64_FORMAT"\n"
		"Number of leaf pages:      "UINT64_FORMAT"\n"
		"Number of tuples:          "UINT64_FORMAT"\n"
		"Number of invalid tuples:  "UINT64_FORMAT"\n"
		"Number of leaf tuples:     "UINT64_FORMAT"\n"
		"Total size of tuples:      "UINT64_FORMAT" bytes\n"
		"Total size of leaf tuples: "UINT64_FORMAT" bytes\n"
		"Total size of index:       "UINT64_FORMAT" bytes\n",
		levels,
		info->numpages,
		info->numleafpages,
		info->numtuple,
		info->numinvalidtuple,
		info->numleaftuple,
		info->tuplesize,
		info->leaftuplesize,
		info->totalsize);

	return gevel_stringinfo_to_text(&out);
}

void
gevel_put_idx_stat_record(ReturnSetInfo *rsinfo, Oid idxOid, const IdxStat *info)
{
	Datum		values[10];
	bool		nulls[10];
	int			levels = (info->numpages == 0) ? 0 : info->level + 1;

	memset(nulls, false, sizeof(nulls));
	values[0] = ObjectIdGetDatum(idxOid);
	values[1] = Int32GetDatum(levels);
	values[2] = Int64GetDatum((int64) info->numpages);
	values[3] = Int64GetDatum((int64) info->numleafpages);
	values[4] = Int64GetDatum((int64) info->numtuple);
	values[5] = Int64GetDatum((int64) info->numinvalidtuple);
	values[6] = Int64GetDatum((int64) info->numleaftuple);
	values[7] = Int64GetDatum((int64) info->tuplesize);
	values[8] = Int64GetDatum((int64) info->leaftuplesize);
	values[9] = Int64GetDatum((int64) info->totalsize);

	tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * Resolve a polymorphic pseudo-type (such as ANYRANGEOID used by GiST
 * multirange_ops) in an index TupleDesc to its concrete representation type.
 */
Oid
gevel_resolve_index_col_type(Relation index, int colno, Oid storedType, List **exprs)
{
	Oid			inputType = InvalidOid;
	Oid			baseType;
	List	   *local_exprs = NIL;

	if (index->rd_index != NULL && colno >= 0 && colno < index->rd_index->indnatts)
	{
		AttrNumber	attnum = index->rd_index->indkey.values[colno];

		if (attnum > 0)
			inputType = get_atttype(index->rd_index->indrelid, attnum);
		else if (attnum == 0)
		{
			List  **exprs_ptr = (exprs != NULL) ? exprs : &local_exprs;
			int		expr_idx = 0;
			int		k;

			for (k = 0; k < colno; k++)
			{
				if (index->rd_index->indkey.values[k] == 0)
					expr_idx++;
			}

			if (*exprs_ptr == NIL)
				*exprs_ptr = RelationGetIndexExpressions(index);

			if (*exprs_ptr != NIL && expr_idx < list_length(*exprs_ptr))
				inputType = exprType((Node *) list_nth(*exprs_ptr, expr_idx));

			if (local_exprs != NIL)
				list_free(local_exprs);
		}
	}

	if (!OidIsValid(inputType))
		return storedType;

	baseType = getBaseType(inputType);

	if (storedType == ANYRANGEOID)
	{
		if (type_is_multirange(baseType))
		{
			Oid		r = get_multirange_range(baseType);

			if (OidIsValid(r))
				return r;
		}
		else if (type_is_range(baseType))
			return baseType;
	}
	else if (storedType == ANYMULTIRANGEOID)
	{
		if (type_is_multirange(baseType))
			return baseType;
		else if (type_is_range(baseType))
		{
			Oid		mr = get_range_multirange(baseType);

			if (OidIsValid(mr))
				return mr;
		}
	}
	else if (storedType == ANYELEMENTOID ||
			 storedType == ANYNONARRAYOID ||
			 storedType == ANYCOMPATIBLEOID ||
			 storedType == ANYCOMPATIBLENONARRAYOID)
	{
		Oid		elem = get_element_type(baseType);

		if (OidIsValid(elem))
			return elem;
		if (OidIsValid(baseType) && get_typtype(baseType) != TYPTYPE_PSEUDO)
			return baseType;
	}
	else if (storedType == CSTRINGOID && baseType == NAMEOID)
		return NAMEOID;

	return storedType;
}

static TupleDesc
gevel_build_tree_print_tupdesc(Relation index, ReturnSetInfo *rsinfo, bool *include_tids_out)
{
	MemoryContext	oldcontext;
	TupleDesc		tupdesc;
	char			attname[NAMEDATALEN];
	bool			include_tids = false;
	int				idx_natts = index->rd_att->natts;
	int				natts;
	int				i;
	Oid				resolved_types[INDEX_MAX_KEYS];
	List		   *exprs = NIL;

	if (rsinfo->expectedDesc != NULL &&
		rsinfo->expectedDesc->natts == idx_natts + 4)
		include_tids = true;

	/* Resolve pseudo-types before switching to per_query_ctx */
	for (i = 0; i < idx_natts; i++)
	{
		Form_pg_attribute attr = INDEX_GET_ATTR(index, i);

		if (get_typtype(attr->atttypid) == TYPTYPE_PSEUDO)
			resolved_types[i] = gevel_resolve_index_col_type(index, i, attr->atttypid, &exprs);
		else
			resolved_types[i] = attr->atttypid;
	}
	if (exprs != NIL)
		list_free(exprs);

	*include_tids_out = include_tids;
	natts = idx_natts + (include_tids ? 4 : 2);

	oldcontext = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);

	tupdesc = CreateTemplateTupleDesc(natts);
	TupleDescInitEntry(tupdesc, 1, "level", INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, 2, "valid", BOOLOID, -1, 0);
	for (i = 0; i < idx_natts; i++)
	{
		Form_pg_attribute attr = INDEX_GET_ATTR(index, i);

		snprintf(attname, sizeof(attname), "z%d", i + 2);
		TupleDescInitEntry(tupdesc,
						   i + 3,
						   attname,
						   resolved_types[i],
						   attr->atttypmod,
						   attr->attndims);
	}
	if (include_tids)
	{
		TupleDescInitEntry(tupdesc, idx_natts + 3, "tid", TIDOID, -1, 0);
		TupleDescInitEntry(tupdesc, idx_natts + 4, "target_tid", TIDOID, -1, 0);
	}

	MemoryContextSwitchTo(oldcontext);

	return tupdesc;
}

Buffer
gevel_read_lock_buffer(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy)
{
	Buffer		buf = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, strategy);

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	return buf;
}

static void
gevel_require_superuser(void)
{
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to use gevel functions")));
}

Oid
gevel_resolve_index_oid(PG_FUNCTION_ARGS)
{
	Oid			relOid = PG_GETARG_OID(0);

	gevel_require_superuser();

	if (!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(relOid)))
		ereport(ERROR,
				(errcode(ERRCODE_UNDEFINED_TABLE),
				 errmsg("relation with OID %u does not exist", relOid)));
	return relOid;
}

/* For the text overloads that cannot be SQL wrappers; resolves like text::regclass */
Oid
gevel_resolve_index_name(PG_FUNCTION_ARGS)
{
	gevel_require_superuser();

	return DatumGetObjectId(DirectFunctionCall1(text_regclass, PG_GETARG_DATUM(0)));
}

static Relation
gevel_validate_index(Relation rel, Relation heapRel, Oid expectedAmOid, bool allowPartitioned)
{
	char		relkind = rel->rd_rel->relkind;
	bool		is_bad_kind = (relkind != RELKIND_INDEX && relkind != RELKIND_PARTITIONED_INDEX);
	bool		is_part = (!allowPartitioned && relkind == RELKIND_PARTITIONED_INDEX);
	bool		wrong_am = (rel->rd_rel->relam != expectedAmOid);

	if (is_bad_kind || is_part || wrong_am)
	{
		char *relname = pstrdup(RelationGetRelationName(rel));

		relation_close(rel, AccessShareLock);
		if (heapRel != NULL)
			table_close(heapRel, AccessShareLock);

		if (is_bad_kind)
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("\"%s\" is not an index", relname)));
		if (is_part)
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("\"%s\" is a partitioned index; inspect individual partition indexes instead",
							relname)));
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not a %s index",
						relname, get_am_name(expectedAmOid))));
	}

	return rel;
}

Relation
gevel_index_open(Oid relOid, Oid expectedAmOid)
{
	return gevel_validate_index(index_open(relOid, AccessShareLock),
								NULL, expectedAmOid, false);
}

static List *
gevel_resolve_target_indexes(Oid rootOid, Oid expectedAmOid, bool keep_child_locks)
{
	Relation	rel;
	List	   *result = NIL;
	List	   *inh;
	ListCell   *lc;

	rel = gevel_validate_index(relation_open(rootOid, AccessShareLock),
							   NULL, expectedAmOid, true);

	if (rel->rd_rel->relkind == RELKIND_INDEX)
	{
		relation_close(rel, keep_child_locks ? NoLock : AccessShareLock);
		return list_make1_oid(rootOid);
	}

	inh = find_all_inheritors(rootOid, AccessShareLock, NULL);
	foreach(lc, inh)
	{
		Oid		childOid = lfirst_oid(lc);

		if (childOid == rootOid)
			continue;

		if (get_rel_relkind(childOid) == RELKIND_INDEX)
		{
			result = lappend_oid(result, childOid);
			if (keep_child_locks)
				continue;
		}
		UnlockRelationOid(childOid, AccessShareLock);
	}
	list_free(inh);

	relation_close(rel, AccessShareLock);
	return result;
}

void
gevel_open_heap_and_index(Oid indexOid, Oid expectedAmOid,
						  Relation *heapRelOut, Relation *indexRelOut)
{
	Oid			heapOid;
	Relation	heapRel;
	Relation	idxRel;

	if (get_rel_relkind(indexOid) == RELKIND_PARTITIONED_INDEX)
	{
		char *relname = get_rel_name(indexOid);

		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is a partitioned index; inspect individual partition indexes instead",
						relname ? relname : "unknown")));
	}

	heapOid = IndexGetRelation(indexOid, true);
	if (!OidIsValid(heapOid))
	{
		char *relname = get_rel_name(indexOid);

		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not an index",
						relname ? relname : "unknown")));
	}

	/* Strict lock hierarchy: table first, then index */
	heapRel = table_open(heapOid, AccessShareLock);
	idxRel = gevel_validate_index(index_open(indexOid, AccessShareLock),
								  heapRel, expectedAmOid, false);

	*heapRelOut = heapRel;
	*indexRelOut = idxRel;
}

Datum
gevel_stat_record_common(PG_FUNCTION_ARGS, Oid amOid, bool needHeap,
						 GevelStatRecordEmitFn emit)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, amOid, !needHeap);

	foreach(lc, indexes)
	{
		Oid			idxOid = lfirst_oid(lc);
		Relation	heapRel = NULL;
		Relation	index;

		if (needHeap)
		{
			if (!OidIsValid(IndexGetRelation(idxOid, true)))
				continue;
			gevel_open_heap_and_index(idxOid, amOid, &heapRel, &index);
		}
		else
			index = gevel_validate_index(index_open(idxOid, NoLock),
										 NULL, amOid, false);

		emit(rsinfo, heapRel, index, idxOid);

		gevel_index_close(index);
		if (heapRel != NULL)
			table_close(heapRel, AccessShareLock);
	}

	list_free(indexes);
	return (Datum) 0;
}

bool
gevel_tree_print_begin(PG_FUNCTION_ARGS, Oid amOid, bool textarg, GevelTreePrintCtx *ctx)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = textarg ? gevel_resolve_index_name(fcinfo)
									 : gevel_resolve_index_oid(fcinfo);
	int				out_natts;

	memset(ctx, 0, sizeof(*ctx));
	ctx->index = gevel_index_open(relOid, amOid);
	ctx->tupdesc = gevel_build_tree_print_tupdesc(ctx->index, rsinfo, &ctx->include_tids);
	ctx->tupstore = gevel_init_materialized_srf(rsinfo, ctx->tupdesc);

	if (RelationGetNumberOfBlocks(ctx->index) == 0)
	{
		gevel_index_close(ctx->index);
		return false;
	}

	ctx->idx_natts = ctx->index->rd_att->natts;
	out_natts = ctx->idx_natts + (ctx->include_tids ? 4 : 2);
	ctx->dvalues = (Datum *) palloc(out_natts * sizeof(Datum));
	ctx->nulls = (bool *) palloc(out_natts * sizeof(bool));
	ctx->tmpctx = AllocSetContextCreate(CurrentMemoryContext,
										"gevel_tree_print_per_tuple",
										ALLOCSET_DEFAULT_SIZES);
	return true;
}

void
gevel_tree_print_end(GevelTreePrintCtx *ctx)
{
	pfree(ctx->dvalues);
	pfree(ctx->nulls);
	MemoryContextDelete(ctx->tmpctx);
	gevel_index_close(ctx->index);
}
