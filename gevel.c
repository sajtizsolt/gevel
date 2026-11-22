#include "postgres.h"

#include "access/genam.h"
#include "access/xact.h"
#include "access/gin.h"
#include "utils/snapmgr.h"
#include "access/gin_private.h"
#include "access/gist.h"
#include "access/gist_private.h"
#include "access/gistscan.h"
#include "access/spgist_private.h"
#include "access/spgist.h"
#include "utils/datum.h"
#ifndef SGLT_GET_NEXTOFFSET
#define SGLT_GET_NEXTOFFSET(tup) ((tup)->nextOffset)
#endif
#include "access/heapam.h"
#include "catalog/index.h"
#include "catalog/pg_am.h"
#include "miscadmin.h"
#include "storage/lmgr.h"
#include "catalog/namespace.h"
#include "tsearch/ts_utils.h"
#include "utils/regproc.h"
#include "utils/varlena.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/fmgroids.h"
#include <fmgr.h>
#include <funcapi.h>
#include "utils/memutils.h"
#include "utils/rel.h"
#include "nodes/nodeFuncs.h"
#include "nodes/tidbitmap.h"
#include "catalog/pg_type.h"
#include "access/relscan.h"
#include "access/skey.h"
#include "access/nbtree.h"
#include "access/brin.h"
#include "access/brin_internal.h"
#include "access/brin_revmap.h"
#include "access/brin_page.h"
#include "access/brin_tuple.h"
#include "catalog/pg_inherits.h"
#include "lib/stringinfo.h"
#include "storage/bufmgr.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"

typedef struct GevelVisitedEntry
{
	uint64		key;
	char		status;
} GevelVisitedEntry;

static inline uint32
gevel_hash_u64(uint64 k)
{
	k ^= k >> 30;
	k *= UINT64CONST(0xbf58476d1ce4e5b9);
	k ^= k >> 27;
	k *= UINT64CONST(0x94d049bb133111eb);
	k ^= k >> 31;
	return (uint32) k;
}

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

typedef gevel_vset_hash gevel_visited_hash;

static gevel_visited_hash *
gevel_visited_init(uint32 nelems)
{
	return gevel_vset_create(CurrentMemoryContext, nelems, NULL);
}

static bool
gevel_visited_mark(gevel_visited_hash *set, uint64 key)
{
	bool		found;

	gevel_vset_insert(set, key, &found);
	return found;
}

static void
gevel_visited_free(gevel_visited_hash *set)
{
	if (set)
		gevel_vset_destroy(set);
}

#define GEVEL_SPGIST_VISIT_KEY(blkno, off) \
	((((uint64) (blkno)) << 16) | (uint64) (off))

#if PG_VERSION_NUM >= 170000
#define GEVEL_BRIN_REVMAP_INIT(index, ppr) brinRevmapInitialize(index, ppr)
#define GEVEL_BRIN_GET_TUPLE(revmap, blk, pbuf, poff, psize, lock) \
	brinGetTupleForHeapBlock(revmap, blk, pbuf, poff, psize, lock)
#else
#define GEVEL_BRIN_REVMAP_INIT(index, ppr) brinRevmapInitialize(index, ppr, NULL)
#define GEVEL_BRIN_GET_TUPLE(revmap, blk, pbuf, poff, psize, lock) \
	brinGetTupleForHeapBlock(revmap, blk, pbuf, poff, psize, lock, NULL)
#endif

#define GIST_USABLE_PAGESIZE  (BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(GISTPageOpaqueData)))
#define BTREE_USABLE_PAGESIZE (BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(BTPageOpaqueData)))

#define INDEX_GET_ATTR(r, i)	TupleDescAttr((r)->rd_att, (i))

static Datum
safe_index_datum(Datum val, Form_pg_attribute att)
{
	if (att->attbyval)
		return val;
	if (att->attlen == -1)
		return PointerGetDatum(PG_DETOAST_DATUM_COPY(val));
	return datumCopy(val, att->attbyval, att->attlen);
}

static void
gevel_extract_index_attrs(Relation index, IndexTuple ituple, int max_natts,
						  bool force_null, Datum *dvalues, bool *nulls)
{
	int			idx_natts = index->rd_att->natts;
	int			i;

	for (i = 0; i < idx_natts; i++)
	{
		if (force_null || (i + 1 > max_natts))
		{
			dvalues[i] = (Datum) 0;
			nulls[i] = true;
		}
		else
		{
			bool	isnull;
			Datum	val = index_getattr(ituple, i + 1, index->rd_att, &isnull);

			if (isnull)
			{
				dvalues[i] = (Datum) 0;
				nulls[i] = true;
			}
			else
			{
				dvalues[i] = safe_index_datum(val, INDEX_GET_ATTR(index, i));
				nulls[i] = false;
			}
		}
	}
}

typedef struct {
	int				maxlevel;
	StringInfoData	out;
	BufferAccessStrategy strategy;
	BlockNumber		totalBlocks;
} IdxInfo;

typedef struct {
	int		level;
	uint64	numpages;
	uint64	numleafpages;
	uint64	numtuple;
	uint64	numinvalidtuple;
	uint64	numleaftuple;
	uint64	tuplesize;
	uint64	leaftuplesize;
	uint64	totalsize;
} IdxStat;

typedef struct {
	BlockNumber blk;
	int			level;
	XLogRecPtr	parent_lsn;
} GevelPrintStackElem;

static inline void
gevel_print_stack_push(GevelPrintStackElem **stack, int *len, int *cap,
					   BlockNumber blk, int level, XLogRecPtr parent_lsn)
{
	if (*len == *cap)
	{
		*cap *= 2;
		*stack = (GevelPrintStackElem *) repalloc(*stack,
												  sizeof(GevelPrintStackElem) * (*cap));
	}
	(*stack)[*len].blk = blk;
	(*stack)[*len].level = level;
	(*stack)[*len].parent_lsn = parent_lsn;
	(*len)++;
}

static inline bool
gevel_gist_should_follow_right(Relation r, BlockNumber blk, Page page, XLogRecPtr parent_lsn)
{
	if (GistFollowRight(page))
		return true;
	if (blk != GIST_ROOT_BLKNO && RelationNeedsWAL(r) &&
		!XLogRecPtrIsInvalid(parent_lsn) &&
		parent_lsn < GistPageGetNSN(page))
		return true;
	return false;
}

static inline bool
gevel_blkno_in_range(Relation rel, BlockNumber blk, BlockNumber *totalBlocks)
{
	if (!BlockNumberIsValid(blk))
		return false;
	if (blk >= *totalBlocks)
		*totalBlocks = RelationGetNumberOfBlocks(rel);
	return blk < *totalBlocks;
}

static text *
gevel_stringinfo_to_text(StringInfo buf)
{
	text	   *res = cstring_to_text_with_len(buf->data, buf->len);

	pfree(buf->data);
	return res;
}

static ReturnSetInfo *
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

static Tuplestorestate *
gevel_init_materialized_srf(PG_FUNCTION_ARGS, TupleDesc tupdesc)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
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

static text *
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

static void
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
static Oid
gevel_resolve_index_col_type(Relation index, int colno, Oid storedType, List **exprs)
{
	Oid			inputType = InvalidOid;
	Oid			baseType;

	if (index->rd_index != NULL && colno >= 0 && colno < index->rd_index->indnatts)
	{
		AttrNumber	attnum = index->rd_index->indkey.values[colno];

		if (attnum > 0)
			inputType = get_atttype(index->rd_index->indrelid, attnum);
		else if (attnum == 0)
		{
			int		expr_idx = 0;
			int		k;

			for (k = 0; k < colno; k++)
			{
				if (index->rd_index->indkey.values[k] == 0)
					expr_idx++;
			}

			if (*exprs == NIL)
				*exprs = RelationGetIndexExpressions(index);

			if (*exprs != NIL && expr_idx < list_length(*exprs))
				inputType = exprType((Node *) list_nth(*exprs, expr_idx));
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
	else if (OidIsValid(baseType) && get_typtype(baseType) != TYPTYPE_PSEUDO)
		return baseType;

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
	Oid				resolved_types_buf[INDEX_MAX_KEYS];
	Oid			   *resolved_types = resolved_types_buf;
	List		   *exprs = NIL;

	if (rsinfo->expectedDesc != NULL &&
		rsinfo->expectedDesc->natts == idx_natts + 4)
		include_tids = true;

	if (idx_natts > INDEX_MAX_KEYS)
		resolved_types = (Oid *) palloc(sizeof(Oid) * idx_natts);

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

	if (resolved_types != resolved_types_buf)
		pfree(resolved_types);

	return tupdesc;
}

static Buffer
gevel_read_buffer(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy)
{
	return ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, strategy);
}

static Buffer
gevel_bt_getbuf(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy)
{
	Buffer buf = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, strategy);

	LockBuffer(buf, BT_READ);
	_bt_checkpage(rel, buf);
	return buf;
}

static Relation checkOpenedRelation(Relation r, Oid PgAmOid);

PG_MODULE_MAGIC;

static void
gevel_require_superuser(void)
{
	if (!superuser())
		ereport(ERROR,
				(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
				 errmsg("must be superuser to use gevel functions")));
}

static Oid
gevel_resolve_index_oid(PG_FUNCTION_ARGS)
{
	Oid argtype;

	gevel_require_superuser();

	argtype = get_fn_expr_argtype(fcinfo->flinfo, 0);
	if (argtype == REGCLASSOID || argtype == OIDOID)
		return PG_GETARG_OID(0);

	{
		text	   *name = PG_GETARG_TEXT_PP(0);
		List	   *relname_list = textToQualifiedNameList(name);
		RangeVar   *relvar = makeRangeVarFromNameList(relname_list);
		Oid			relOid = RangeVarGetRelid(relvar, NoLock, false);

		PG_FREE_IF_COPY(name, 0);
		return relOid;
	}
}

static List *
gevel_resolve_target_indexes(Oid rootOid, Oid expectedAmOid, bool keep_child_locks)
{
	Relation	rel;
	char		relkind;
	Oid			relam;
	List	   *result = NIL;

	gevel_require_superuser();

	rel = relation_open(rootOid, AccessShareLock);
	relkind = rel->rd_rel->relkind;
	relam = rel->rd_rel->relam;

	if (relkind != RELKIND_INDEX && relkind != RELKIND_PARTITIONED_INDEX)
	{
		char *relname = pstrdup(RelationGetRelationName(rel));

		relation_close(rel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is not an index", relname)));
	}

	if (relam != expectedAmOid)
	{
		char *ns = get_namespace_name(RelationGetNamespace(rel));
		char *relname = pstrdup(RelationGetRelationName(rel));

		relation_close(rel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Index %s.%s has wrong type", ns ? ns : "", relname)));
	}

	if (relkind == RELKIND_INDEX)
	{
		relation_close(rel, keep_child_locks ? NoLock : AccessShareLock);
		return list_make1_oid(rootOid);
	}

	{
		List	   *inh = find_all_inheritors(rootOid, AccessShareLock, NULL);
		ListCell   *lc;

		foreach(lc, inh)
		{
			Oid		childOid = lfirst_oid(lc);
			char	childKind;

			if (childOid == rootOid)
				continue;

			childKind = get_rel_relkind(childOid);
			if (childKind == RELKIND_INDEX)
			{
				result = lappend_oid(result, childOid);
				if (!keep_child_locks)
					UnlockRelationOid(childOid, AccessShareLock);
			}
			else
				UnlockRelationOid(childOid, AccessShareLock);
		}
		list_free(inh);
	}

	relation_close(rel, AccessShareLock);
	return result;
}

static Relation
gevel_index_open(Oid relOid, Oid expectedAmOid)
{
	return checkOpenedRelation(
				index_open(relOid, AccessShareLock), expectedAmOid);
}

#define gevel_index_close(r)	index_close((r), AccessShareLock)

#define gist_index_open(relOid)		gevel_index_open((relOid), GIST_AM_OID)
#define gist_index_close(r)			gevel_index_close(r)

#define gin_index_open(relOid)		gevel_index_open((relOid), GIN_AM_OID)
#define gin_index_close(r)			gevel_index_close(r)

#define btree_index_open(relOid)	gevel_index_open((relOid), BTREE_AM_OID)
#define btree_index_close(r)		gevel_index_close(r)

#define brin_index_close(r)			gevel_index_close(r)

#define spgist_index_open(relOid)	gevel_index_open((relOid), SPGIST_AM_OID)
#define spgist_index_close(r)		gevel_index_close(r)

static inline void
gevel_open_heap_and_index(Oid indexOid, Oid expectedAmOid,
						  Relation *heapRelOut, Relation *indexRelOut)
{
	Oid			heapOid;
	Relation	heapRel;
	Relation	idxRel;

	gevel_require_superuser();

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
	idxRel = index_open(indexOid, AccessShareLock);

	if (idxRel->rd_index == NULL)
	{
		char *ns = get_namespace_name(RelationGetNamespace(idxRel));
		char *relname = pstrdup(RelationGetRelationName(idxRel));

		index_close(idxRel, AccessShareLock);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Relation %s.%s is not an index",
						ns ? ns : "", relname)));
	}

	if (idxRel->rd_rel->relam != expectedAmOid)
	{
		char *ns = get_namespace_name(RelationGetNamespace(idxRel));
		char *relname = pstrdup(RelationGetRelationName(idxRel));

		index_close(idxRel, AccessShareLock);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Index %s.%s has wrong type",
						ns ? ns : "", relname)));
	}

	*heapRelOut = heapRel;
	*indexRelOut = idxRel;
}

static Relation
checkOpenedRelation(Relation r, Oid PgAmOid)
{
	gevel_require_superuser();

	if (r->rd_index == NULL)
	{
		char *ns = get_namespace_name(RelationGetNamespace(r));
		char *relname = pstrdup(RelationGetRelationName(r));

		relation_close(r, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Relation %s.%s is not an index",
						ns ? ns : "", relname)));
	}

	if (r->rd_rel->relkind == RELKIND_PARTITIONED_INDEX)
	{
		char *relname = pstrdup(RelationGetRelationName(r));

		relation_close(r, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("\"%s\" is a partitioned index; inspect individual partition indexes instead",
						relname)));
	}

	if (r->rd_rel->relam != PgAmOid)
	{
		char *ns = get_namespace_name(RelationGetNamespace(r));
		char *relname = pstrdup(RelationGetRelationName(r));

		relation_close(r, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Index %s.%s has wrong type",
						ns ? ns : "", relname)));
	}

	return r;
}

typedef struct {
	BlockNumber		blk;
	OffsetNumber	off;
} GevelGistChild;

static void
gist_dumptree(Relation r, int level, BlockNumber blk, OffsetNumber coff,
			  XLogRecPtr parent_lsn, IdxInfo *info, gevel_visited_hash *visited)
{
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	for (;;)
	{
		Buffer			buffer;
		Page			page;
		IndexTuple		which;
		ItemId			iid;
		OffsetNumber	i,
						maxoff;
		int				exactFree;
		int				freeSpace;
		int				used;
		int				validTuples = 0;
		BlockNumber		rightlink;
		XLogRecPtr		page_lsn;
		bool			followRight;
		bool			descend;
		GevelGistChild	children_buf[256];
		GevelGistChild *children = NULL;
		int				nchildren = 0;

		CHECK_FOR_INTERRUPTS();

		if (!gevel_blkno_in_range(r, blk, &info->totalBlocks))
			return;

		if (gevel_visited_mark(visited, blk))
			return;

		buffer = gevel_read_buffer(r, blk, info->strategy);
		LockBuffer(buffer, GIST_SHARE);
		page = (Page) BufferGetPage(buffer);

		if (PageIsNew(page) || GistPageIsDeleted(page))
		{
			UnlockReleaseBuffer(buffer);
			return;
		}

		maxoff = PageGetMaxOffsetNumber(page);
		descend = !GistPageIsLeaf(page) && (info->maxlevel < 0 || level < info->maxlevel);
		if (descend && maxoff >= FirstOffsetNumber)
			children = (maxoff <= (OffsetNumber) lengthof(children_buf))
							? children_buf
							: (GevelGistChild *) palloc(sizeof(GevelGistChild) * maxoff);

		for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
		{
			iid = PageGetItemId(page, i);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;
			validTuples++;

			if (descend)
			{
				BlockNumber childBlk;

				which = (IndexTuple) PageGetItem(page, iid);
				/* GistTupleIsInvalid only invalidates the union key, not childBlk */
				childBlk = ItemPointerGetBlockNumber(&(which->t_tid));
				if (BlockNumberIsValid(childBlk))
				{
					children[nchildren].blk = childBlk;
					children[nchildren].off = i;
					nchildren++;
				}
			}
		}

		exactFree = (int) PageGetExactFreeSpace(page);
		used = ((int) GIST_USABLE_PAGESIZE > exactFree) ? ((int) GIST_USABLE_PAGESIZE - exactFree) : 0;
		freeSpace = (int) PageGetFreeSpace(page);
		rightlink = GistPageGetOpaque(page)->rightlink;
		page_lsn = PageGetLSN(page);
		followRight = gevel_gist_should_follow_right(r, blk, page, parent_lsn);
		UnlockReleaseBuffer(buffer);

		appendStringInfoSpaces(&info->out, level * 4);
		appendStringInfo(&info->out, "%d(l:%d) blk: %u numTuple: %d free: %db(%.2f%%) rightlink:%u (%s)\n",
			coff,
			level,
			blk,
			validTuples,
			freeSpace,
			100.0 * ((float) used) / ((float) GIST_USABLE_PAGESIZE),
			rightlink,
			(rightlink == InvalidBlockNumber) ? "InvalidBlockNumber" : "OK");

		if (children != NULL)
		{
			int c;

			for (c = 0; c < nchildren; c++)
				gist_dumptree(r, level + 1, children[c].blk, children[c].off,
							  page_lsn, info, visited);
			if (children != children_buf)
				pfree(children);
		}

		if (followRight && gevel_blkno_in_range(r, rightlink, &info->totalBlocks))
		{
			blk = rightlink;
			continue;
		}
		break;
	}
}

PG_FUNCTION_INFO_V1(gist_tree);
Datum	gist_tree(PG_FUNCTION_ARGS);
Datum
gist_tree(PG_FUNCTION_ARGS)
{
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	IdxInfo		info;

	index = gist_index_open(relOid);

	info.maxlevel = (PG_NARGS() > 1) ? PG_GETARG_INT32(1) : -1;
	initStringInfo(&info.out);
	info.strategy = GetAccessStrategy(BAS_BULKREAD);
	info.totalBlocks = RelationGetNumberOfBlocks(index);

	if (info.totalBlocks > 0)
	{
		gevel_visited_hash *visited = gevel_visited_init(Min(info.totalBlocks, 1024));

		gist_dumptree(index, 0, GIST_ROOT_BLKNO, 0, InvalidXLogRecPtr, &info, visited);
		gevel_visited_free(visited);
	}

	FreeAccessStrategy(info.strategy);
	gist_index_close(index);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&info.out));
}

static void
gevel_compute_gist_stat(Relation index, IdxStat *info)
{
	BlockNumber totalBlocks = RelationGetNumberOfBlocks(index);

	memset(info, 0, sizeof(IdxStat));

	if (totalBlocks > 0)
	{
		BufferAccessStrategy strategy = GetAccessStrategy(BAS_BULKREAD);
		gevel_visited_hash *visited = gevel_visited_init(Min(totalBlocks, 1024));
		GevelPrintStackElem *stack;
		int			stack_len = 0;
		int			stack_cap = 64;

		stack = (GevelPrintStackElem *) palloc(sizeof(GevelPrintStackElem) * stack_cap);

		if (!gevel_visited_mark(visited, GIST_ROOT_BLKNO))
			gevel_print_stack_push(&stack, &stack_len, &stack_cap,
								   GIST_ROOT_BLKNO, 0, InvalidXLogRecPtr);

		while (stack_len > 0)
		{
			GevelPrintStackElem cur = stack[--stack_len];
			Buffer		buffer;
			Page		page;
			IndexTuple	which;
			ItemId		iid;
			OffsetNumber i,
						maxoff;
			int			used;
			int			freeSpace;
			BlockNumber rightlink;
			XLogRecPtr	page_lsn;
			bool		followRight;
			bool		isLeaf;
			BlockNumber children_buf[256];
			BlockNumber *children = NULL;
			int			nchildren = 0;

			CHECK_FOR_INTERRUPTS();

			if (!gevel_blkno_in_range(index, cur.blk, &totalBlocks))
				continue;

			buffer = gevel_read_buffer(index, cur.blk, strategy);
			LockBuffer(buffer, GIST_SHARE);
			page = (Page) BufferGetPage(buffer);

			if (PageIsNew(page) || GistPageIsDeleted(page))
			{
				UnlockReleaseBuffer(buffer);
				continue;
			}

			maxoff = PageGetMaxOffsetNumber(page);
			freeSpace = (int) PageGetExactFreeSpace(page);
			used = ((int) GIST_USABLE_PAGESIZE > freeSpace) ? ((int) GIST_USABLE_PAGESIZE - freeSpace) : 0;
			rightlink = GistPageGetOpaque(page)->rightlink;
			page_lsn = PageGetLSN(page);
			followRight = gevel_gist_should_follow_right(index, cur.blk, page, cur.parent_lsn);
			isLeaf = GistPageIsLeaf(page);

			info->numpages++;
			info->tuplesize += used;
			info->totalsize += BLCKSZ;
			if (info->level < cur.level)
				info->level = cur.level;

			if (isLeaf)
			{
				info->numleafpages++;
				info->leaftuplesize += used;
				for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
				{
					iid = PageGetItemId(page, i);
					if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
						continue;
					info->numtuple++;
					info->numleaftuple++;
					if (ItemIdIsDead(iid))
						info->numinvalidtuple++;
				}
			}
			else
			{
				if (maxoff >= FirstOffsetNumber)
					children = (maxoff <= (OffsetNumber) lengthof(children_buf))
									? children_buf
									: (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);

				for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
				{
					BlockNumber childBlk;

					iid = PageGetItemId(page, i);
					if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
						continue;
					info->numtuple++;
					which = (IndexTuple) PageGetItem(page, iid);
					if (GistTupleIsInvalid(which))
						info->numinvalidtuple++;
					/* Still descend into childBlk even when union key is invalid */
					childBlk = ItemPointerGetBlockNumber(&(which->t_tid));
					if (BlockNumberIsValid(childBlk))
						children[nchildren++] = childBlk;
				}
			}

			UnlockReleaseBuffer(buffer);

			/* Push rightlink first, then children in reverse for left-to-right DFS */
			if (followRight && gevel_blkno_in_range(index, rightlink, &totalBlocks) &&
				!gevel_visited_mark(visited, rightlink))
				gevel_print_stack_push(&stack, &stack_len, &stack_cap,
									   rightlink, cur.level, cur.parent_lsn);

			if (children != NULL)
			{
				int c;

				for (c = nchildren - 1; c >= 0; c--)
				{
					if (gevel_blkno_in_range(index, children[c], &totalBlocks) &&
						!gevel_visited_mark(visited, children[c]))
						gevel_print_stack_push(&stack, &stack_len, &stack_cap,
											   children[c], cur.level + 1, page_lsn);
				}
				if (children != children_buf)
					pfree(children);
			}
		}

		pfree(stack);
		gevel_visited_free(visited);
		FreeAccessStrategy(strategy);
	}
}

PG_FUNCTION_INFO_V1(gist_stat);
Datum	gist_stat(PG_FUNCTION_ARGS);
Datum
gist_stat(PG_FUNCTION_ARGS)
{
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	IdxStat		info;

	index = gist_index_open(relOid);
	gevel_compute_gist_stat(index, &info);
	gist_index_close(index);

	PG_RETURN_TEXT_P(gevel_format_idx_stat(&info));
}

PG_FUNCTION_INFO_V1(gist_stat_record);
Datum gist_stat_record(PG_FUNCTION_ARGS);
Datum
gist_stat_record(PG_FUNCTION_ARGS)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, GIST_AM_OID, true);

	foreach(lc, indexes)
	{
		Oid			idxOid = lfirst_oid(lc);
		Relation	index = checkOpenedRelation(index_open(idxOid, NoLock), GIST_AM_OID);
		IdxStat		info;

		gevel_compute_gist_stat(index, &info);
		gist_index_close(index);
		gevel_put_idx_stat_record(rsinfo, idxOid, &info);
	}

	list_free(indexes);
	return (Datum) 0;
}

PG_FUNCTION_INFO_V1(gist_print);
Datum	gist_print(PG_FUNCTION_ARGS);
Datum
gist_print(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index;
	bool			include_tids = false;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BlockNumber		totalBlocks;
	int				idx_natts;
	int				out_natts;
	Datum		   *dvalues;
	bool		   *nulls;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited;
	MemoryContext	tmpctx;
	GevelPrintStackElem *stack;
	int				stack_len = 0;
	int				stack_cap = 64;

	index = gist_index_open(relOid);
	tupdesc = gevel_build_tree_print_tupdesc(index, rsinfo, &include_tids);
	tupstore = gevel_init_materialized_srf(fcinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks == 0)
	{
		gist_index_close(index);
		return (Datum) 0;
	}

	idx_natts = index->rd_att->natts;
	out_natts = idx_natts + (include_tids ? 4 : 2);
	dvalues = (Datum *) palloc(out_natts * sizeof(Datum));
	nulls = (bool *) palloc(out_natts * sizeof(bool));
	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(totalBlocks, 1024));
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "gist_print_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	stack = (GevelPrintStackElem *) palloc(sizeof(GevelPrintStackElem) * stack_cap);

	if (!gevel_visited_mark(visited, GIST_ROOT_BLKNO))
		gevel_print_stack_push(&stack, &stack_len, &stack_cap,
							   GIST_ROOT_BLKNO, 1, InvalidXLogRecPtr);

	while (stack_len > 0)
	{
		GevelPrintStackElem cur = stack[--stack_len];
		Buffer				buffer;
		Page				page;
		PGAlignedBlock		pageCopy;
		Page				p;
		OffsetNumber		maxoff;
		OffsetNumber		off;
		bool				isLeaf;
		bool				followRight;
		BlockNumber			rightlink;
		XLogRecPtr			page_lsn;
		int					key_natts;
		BlockNumber			children_buf[256];
		BlockNumber		   *children = NULL;
		int					nchildren = 0;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_buffer(index, cur.blk, strategy);
		LockBuffer(buffer, GIST_SHARE);
		page = (Page) BufferGetPage(buffer);

		if (PageIsNew(page) || GistPageIsDeleted(page))
		{
			UnlockReleaseBuffer(buffer);
			continue;
		}

		memcpy(pageCopy.data, page, BLCKSZ);
		UnlockReleaseBuffer(buffer);

		p = (Page) pageCopy.data;
		maxoff = PageGetMaxOffsetNumber(p);
		isLeaf = GistPageIsLeaf(p);
		page_lsn = PageGetLSN(p);
		followRight = gevel_gist_should_follow_right(index, cur.blk, p, cur.parent_lsn);
		rightlink = GistPageGetOpaque(p)->rightlink;
		key_natts = isLeaf
						? idx_natts
						: IndexRelationGetNumberOfKeyAttributes(index);

		if (!isLeaf && maxoff >= FirstOffsetNumber)
			children = (maxoff <= (OffsetNumber) lengthof(children_buf))
							? children_buf
							: (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);

		for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
		{
			ItemId			iid = PageGetItemId(p, off);
			IndexTuple		ituple;
			bool			isInvalidKey;
			bool			isValid;
			ItemPointerData tup_tid;
			ItemPointerData target_tid;
			MemoryContext	oldcontext;

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			ituple = (IndexTuple) PageGetItem(p, iid);
			isInvalidKey = (!isLeaf && GistTupleIsInvalid(ituple));
			isValid = !isInvalidKey && !(isLeaf && ItemIdIsDead(iid));

			if (!isLeaf)
			{
				BlockNumber downlink = ItemPointerGetBlockNumber(&(ituple->t_tid));

				if (gevel_blkno_in_range(index, downlink, &totalBlocks))
					children[nchildren++] = downlink;
			}

			MemoryContextReset(tmpctx);
			oldcontext = MemoryContextSwitchTo(tmpctx);

			dvalues[0] = Int32GetDatum(cur.level);
			nulls[0] = false;
			dvalues[1] = BoolGetDatum(isValid);
			nulls[1] = false;

			gevel_extract_index_attrs(index, ituple, key_natts, isInvalidKey,
									  dvalues + 2, nulls + 2);

			if (include_tids)
			{
				int base = idx_natts + 2;

				ItemPointerSet(&tup_tid, cur.blk, off);
				target_tid = ituple->t_tid;

				dvalues[base] = PointerGetDatum(&tup_tid);
				nulls[base] = false;
				dvalues[base + 1] = PointerGetDatum(&target_tid);
				nulls[base + 1] = false;
			}

			MemoryContextSwitchTo(oldcontext);
			tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);
		}

		/* Push rightlink first, then children in reverse so DFS visits children left-to-right */
		if (followRight && gevel_blkno_in_range(index, rightlink, &totalBlocks) &&
			!gevel_visited_mark(visited, rightlink))
			gevel_print_stack_push(&stack, &stack_len, &stack_cap,
								   rightlink, cur.level, cur.parent_lsn);

		if (children != NULL)
		{
			int c;

			for (c = nchildren - 1; c >= 0; c--)
			{
				if (!gevel_visited_mark(visited, children[c]))
					gevel_print_stack_push(&stack, &stack_len, &stack_cap,
										   children[c], cur.level + 1, page_lsn);
			}
			if (children != children_buf)
				pfree(children);
		}
	}

	pfree(stack);
	pfree(dvalues);
	pfree(nulls);
	MemoryContextDelete(tmpctx);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
	gist_index_close(index);
	return (Datum) 0;
}

static uint64
ginDataLeafPageCountItems(Page page)
{
	if (GinPageIsCompressed(page))
	{
		char	   *ptr = (char *) GinDataLeafPageGetPostingList(page);
		char	   *endptr = ptr + GinDataLeafPageGetPostingListSize(page);
		uint64		count = 0;

		while (ptr < endptr)
		{
			GinPostingList *seg = (GinPostingList *) ptr;
			int			i;

			count++;
			for (i = 0; i < seg->nbytes; i++)
			{
				if ((seg->bytes[i] & 0x80) == 0)
					count++;
			}
			ptr = (char *) GinNextPostingListSegment(seg);
		}
		return count;
	}
	return (uint64) GinPageGetOpaque(page)->maxoff;
}

PG_FUNCTION_INFO_V1(gin_stat);
Datum	gin_stat(PG_FUNCTION_ARGS);
Datum
gin_stat(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	int				attnum = (PG_NARGS() == 2) ? PG_GETARG_INT32(1) : 0;
	Relation		index = gin_index_open(relOid);
	GinState		ginstate;
	Form_pg_attribute att;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BufferAccessStrategy strategy;
	BlockNumber		totalBlocks;
	BlockNumber		blkno;
	gevel_visited_hash *visited_entry;
	MemoryContext	tmpctx;
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	bool			have_page = false;
	OffsetNumber	target_attnum;
	Datum			values[2];
	bool			nulls[2];

	if (attnum < 0 || attnum >= index->rd_att->natts)
	{
		gin_index_close(index);
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("Wrong column's number")));
	}

	initGinState(&ginstate, index);
	att = INDEX_GET_ATTR(index, attnum);

	oldcontext = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
	tupdesc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(tupdesc, 1, "value",
					   att->atttypid, att->atttypmod, att->attndims);
	TupleDescInitEntry(tupdesc, 2, "nrow", INT4OID, -1, 0);
	MemoryContextSwitchTo(oldcontext);

	tupstore = gevel_init_materialized_srf(fcinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks <= GIN_ROOT_BLKNO)
	{
		gin_index_close(index);
		return (Datum) 0;
	}

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited_entry = gevel_visited_init(64);
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "gin_stat_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	target_attnum = (OffsetNumber) (attnum + 1);
	blkno = GIN_ROOT_BLKNO;

	/* Descend internal entry pages using binary search on attnum */
	while (gevel_blkno_in_range(index, blkno, &totalBlocks))
	{
		Buffer			buffer;
		Page			page;
		OffsetNumber	maxoff;
		OffsetNumber	chosen_off;
		bool			rightmost;
		BlockNumber		nextblk;

		CHECK_FOR_INTERRUPTS();

		if (gevel_visited_mark(visited_entry, blkno))
			break;

		buffer = gevel_read_buffer(index, blkno, strategy);
		LockBuffer(buffer, GIN_SHARE);
		page = BufferGetPage(buffer);

		if (PageIsNew(page))
		{
			UnlockReleaseBuffer(buffer);
			break;
		}

		if (GinPageIsDeleted(page))
		{
			rightmost = GinPageRightMost(page);
			nextblk = GinPageGetOpaque(page)->rightlink;
			UnlockReleaseBuffer(buffer);
			if (rightmost)
				break;
			blkno = nextblk;
			continue;
		}

		if (GinPageIsLeaf(page))
		{
			memcpy(pageCopy.data, page, BLCKSZ);
			UnlockReleaseBuffer(buffer);
			have_page = true;
			break;
		}

		maxoff = PageGetMaxOffsetNumber(page);
		if (maxoff < FirstOffsetNumber)
		{
			UnlockReleaseBuffer(buffer);
			break;
		}

		rightmost = GinPageRightMost(page);
		nextblk = GinPageGetOpaque(page)->rightlink;

		if (attnum == 0)
		{
			chosen_off = FirstOffsetNumber;
		}
		else
		{
			OffsetNumber	lo = FirstOffsetNumber;
			OffsetNumber	hi = rightmost ? (maxoff - 1) : maxoff;
			OffsetNumber	found = InvalidOffsetNumber;

			while (lo <= hi)
			{
				OffsetNumber	mid = lo + (hi - lo) / 2;
				ItemId			iid = PageGetItemId(page, mid);
				IndexTuple		itup;
				OffsetNumber	tup_attnum;

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					break;
				itup = (IndexTuple) PageGetItem(page, iid);
				tup_attnum = gintuple_get_attrnum(&ginstate, itup);

				if (tup_attnum >= target_attnum)
				{
					found = mid;
					if (mid == FirstOffsetNumber)
						break;
					hi = mid - 1;
				}
				else
					lo = mid + 1;
			}

			if (found != InvalidOffsetNumber)
				chosen_off = found;
			else if (rightmost)
				chosen_off = maxoff;
			else
			{
				UnlockReleaseBuffer(buffer);
				blkno = nextblk;
				continue;
			}
		}

		{
			ItemId		iid = PageGetItemId(page, chosen_off);
			IndexTuple	itup;

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
			{
				UnlockReleaseBuffer(buffer);
				break;
			}
			itup = (IndexTuple) PageGetItem(page, iid);
			blkno = GinItemPointerGetBlockNumber(&itup->t_tid);
		}
		UnlockReleaseBuffer(buffer);
	}

	/* Scan entry leaf pages from the copied page without holding buffer locks */
	while (have_page)
	{
		Page			p = (Page) pageCopy.data;
		OffsetNumber	maxoff = PageGetMaxOffsetNumber(p);
		OffsetNumber	off;
		bool			rightmost = GinPageRightMost(p);
		BlockNumber		nextblk = GinPageGetOpaque(p)->rightlink;
		bool			done = false;

		if (!GinPageIsDeleted(p))
		{
			for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
			{
				ItemId			iid = PageGetItemId(p, off);
				IndexTuple		itup;
				OffsetNumber	tup_attnum;
				GinNullCategory	category;
				Datum			key;

				CHECK_FOR_INTERRUPTS();

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;

				itup = (IndexTuple) PageGetItem(p, iid);
				tup_attnum = gintuple_get_attrnum(&ginstate, itup);

				if (tup_attnum < target_attnum)
					continue;
				if (tup_attnum > target_attnum)
				{
					done = true;
					break;
				}

				MemoryContextReset(tmpctx);
				key = gintuple_get_key(&ginstate, itup, &category);
				if (category != GIN_CAT_NORM_KEY)
				{
					values[0] = (Datum) 0;
					nulls[0] = true;
				}
				else
				{
					MemoryContext tupctx = MemoryContextSwitchTo(tmpctx);

					values[0] = safe_index_datum(key, att);
					MemoryContextSwitchTo(tupctx);
					nulls[0] = false;
				}

				nulls[1] = false;
				if (GinIsPostingTree(itup))
				{
					BlockNumber			rootblkno = GinGetPostingTree(itup);
					GinBtreeData		btree;
					GinBtreeStack	   *stack;
					uint64				totalRows = 0;
					gevel_visited_hash *visited_data = gevel_visited_init(16);
					Buffer				curbuf;
					bool				is_stack_buf = true;

#if PG_VERSION_NUM >= 170000
					stack = ginScanBeginPostingTree(&btree, index, rootblkno);
#else
					stack = ginScanBeginPostingTree(&btree, index, rootblkno, NULL);
#endif
					curbuf = stack->buffer;
					for (;;)
					{
						Page		dpage = BufferGetPage(curbuf);
						BlockNumber	dblkno = BufferGetBlockNumber(curbuf);
						BlockNumber	dnextblk;
						bool		drightmost;

						CHECK_FOR_INTERRUPTS();
						if (gevel_visited_mark(visited_data, dblkno))
						{
							LockBuffer(curbuf, GIN_UNLOCK);
							if (!is_stack_buf)
								ReleaseBuffer(curbuf);
							break;
						}

						if (!PageIsNew(dpage) && !GinPageIsDeleted(dpage) &&
							GinPageIsLeaf(dpage))
							totalRows += ginDataLeafPageCountItems(dpage);

						drightmost = GinPageRightMost(dpage);
						dnextblk = GinPageGetOpaque(dpage)->rightlink;
						LockBuffer(curbuf, GIN_UNLOCK);
						if (!is_stack_buf)
							ReleaseBuffer(curbuf);

						if (drightmost || !gevel_blkno_in_range(index, dnextblk, &totalBlocks))
							break;

						curbuf = gevel_read_buffer(index, dnextblk, strategy);
						LockBuffer(curbuf, GIN_SHARE);
						is_stack_buf = false;
					}
					gevel_visited_free(visited_data);
					freeGinBtreeStack(stack);
					values[1] = Int32GetDatum((totalRows > PG_INT32_MAX)
											  ? PG_INT32_MAX
											  : (int32) totalRows);
				}
				else
				{
					values[1] = Int32GetDatum(GinGetNPosting(itup));
				}

				tuplestore_putvalues(tupstore, rsinfo->setDesc, values, nulls);
			}
		}

		have_page = false;
		if (done || rightmost || !gevel_blkno_in_range(index, nextblk, &totalBlocks))
			break;
		if (gevel_visited_mark(visited_entry, nextblk))
			break;

		{
			Buffer	buffer = gevel_read_buffer(index, nextblk, strategy);
			Page	page;

			LockBuffer(buffer, GIN_SHARE);
			page = BufferGetPage(buffer);
			if (!PageIsNew(page))
			{
				memcpy(pageCopy.data, page, BLCKSZ);
				have_page = true;
			}
			UnlockReleaseBuffer(buffer);
		}
	}

	MemoryContextDelete(tmpctx);
	gevel_visited_free(visited_entry);
	FreeAccessStrategy(strategy);
	gin_index_close(index);
	return (Datum) 0;
}

PG_FUNCTION_INFO_V1(gin_count_estimate);
Datum gin_count_estimate(PG_FUNCTION_ARGS);
Datum
gin_count_estimate(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	Relation		index;
	Relation		heapRel;
	IndexScanDesc	scan;
	int64			count = 0;
	int64			exact_tuples = 0;
	int64			lossy_pages = 0;
	ScanKeyData		key;
	TIDBitmap	   *bitmap;

	gevel_open_heap_and_index(indexOid, GIN_AM_OID, &heapRel, &index);

	if (!index->rd_index->indisvalid)
	{
		char *idxname = pstrdup(RelationGetRelationName(index));

		gin_index_close(index);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("index \"%s\" is not valid", idxname)));
	}

	if (index->rd_opcintype[0] != TSVECTOROID)
	{
		gin_index_close(index);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("Column type is not a tsvector")));
	}

	bitmap = tbm_create(work_mem * 1024L, NULL);

	ScanKeyEntryInitialize(&key, 0, 1, TSearchStrategyNumber, InvalidOid,
						   index->rd_indcollation[0], F_TS_MATCH_VQ,
						   PG_GETARG_DATUM(1));

#if PG_VERSION_NUM >= 180000
	scan = index_beginscan_bitmap(index, SnapshotSelf, NULL, 1);
#else
	scan = index_beginscan_bitmap(index, SnapshotSelf, 1);
#endif
	index_rescan(scan, &key, 1, NULL, 0);

	count = index_getbitmap(scan, bitmap);

#if PG_VERSION_NUM >= 180000
	{
		TBMPrivateIterator *iter = tbm_begin_private_iterate(bitmap);
		TBMIterateResult tbmres;

		while (tbm_private_iterate(iter, &tbmres))
		{
			if (tbmres.lossy)
				lossy_pages++;
			else
			{
				OffsetNumber offs[TBM_MAX_TUPLES_PER_PAGE];
				exact_tuples += tbm_extract_page_tuple(&tbmres, offs, TBM_MAX_TUPLES_PER_PAGE);
			}
		}
		tbm_end_private_iterate(iter);
	}
#else
	{
		TBMIterator *iter = tbm_begin_iterate(bitmap);
		TBMIterateResult *tbmres;

		while ((tbmres = tbm_iterate(iter)) != NULL)
		{
			if (tbmres->ntuples < 0)
				lossy_pages++;
			else
				exact_tuples += tbmres->ntuples;
		}
		tbm_end_iterate(iter);
	}
#endif
	if (exact_tuples + lossy_pages > count)
		count = exact_tuples + lossy_pages;

	tbm_free(bitmap);

	index_endscan( scan );
	gin_index_close(index);
	table_close(heapRel, AccessShareLock);

	PG_RETURN_INT64(count);
}

typedef struct SpGistPageStat
{
	BlockNumber totalPages;
	BlockNumber deletedPages;
	BlockNumber innerPages;
	BlockNumber leafPages;
	BlockNumber emptyPages;
	uint64		usedSpace;
	uint64		usedLeafSpace;
	uint64		usedInnerSpace;
	uint64		freeSpace;
	double		fillRatio;
	int64		leafTuples;
	int64		innerTuples;
	int64		nAllTheSame;
	int64		nLeafPlaceholder;
	int64		nInnerPlaceholder;
	int64		nLeafRedirect;
	int64		nInnerRedirect;
} SpGistPageStat;

static void
gevel_compute_spgist_stat(Relation index, SpGistPageStat *st)
{
	BlockNumber blkno;
	BlockNumber totalBlocks = RelationGetNumberOfBlocks(index);
	int			bufferSize = BLCKSZ - MAXALIGN(sizeof(SpGistPageOpaqueData)) - SizeOfPageHeaderData;
	BufferAccessStrategy strategy;

	memset(st, 0, sizeof(SpGistPageStat));

	if (totalBlocks <= 1)
		return;

	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = SPGIST_ROOT_BLKNO; blkno < totalBlocks; blkno++)
	{
		Buffer	buffer;
		Page	page;
		int		pageFree;
		uint64	used;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_buffer(index, blkno, strategy);
		LockBuffer(buffer, BUFFER_LOCK_SHARE);

		page = BufferGetPage(buffer);

		if (PageIsNew(page) || SpGistPageIsDeleted(page))
		{
			st->deletedPages++;
			UnlockReleaseBuffer(buffer);
			continue;
		}

		if (SpGistPageIsLeaf(page))
		{
			OffsetNumber i,
						max = PageGetMaxOffsetNumber(page);

			st->leafPages++;
			st->nLeafPlaceholder += SpGistPageGetOpaque(page)->nPlaceholder;
			st->nLeafRedirect += SpGistPageGetOpaque(page)->nRedirection;
			for (i = FirstOffsetNumber; i <= max; i = OffsetNumberNext(i))
			{
				ItemId iid = PageGetItemId(page, i);
				if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
				{
					SpGistDeadTuple dt = (SpGistDeadTuple) PageGetItem(page, iid);
					if (dt->tupstate == SPGIST_LIVE)
						st->leafTuples++;
				}
			}
		}
		else
		{
			OffsetNumber i,
						max = PageGetMaxOffsetNumber(page);

			st->innerPages++;
			st->nInnerPlaceholder += SpGistPageGetOpaque(page)->nPlaceholder;
			st->nInnerRedirect += SpGistPageGetOpaque(page)->nRedirection;
			for (i = FirstOffsetNumber; i <= max; i = OffsetNumberNext(i))
			{
				ItemId iid = PageGetItemId(page, i);
				if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
				{
					SpGistInnerTuple it = (SpGistInnerTuple) PageGetItem(page, iid);
					if (it->tupstate == SPGIST_LIVE)
					{
						st->innerTuples++;
						if (it->allTheSame)
							st->nAllTheSame++;
					}
				}
			}
		}

		pageFree = PageGetExactFreeSpace(page);
		used = (bufferSize > pageFree) ? (uint64) (bufferSize - pageFree) : 0;

		st->usedSpace += used;
		if (SpGistPageIsLeaf(page))
			st->usedLeafSpace += used;
		else
			st->usedInnerSpace += used;

		if (pageFree == bufferSize)
			st->emptyPages++;

		UnlockReleaseBuffer(buffer);
	}

	FreeAccessStrategy(strategy);

	st->totalPages = totalBlocks - 1;	/* discount metapage */
	{
		BlockNumber livePages = (st->totalPages > st->deletedPages) ? (st->totalPages - st->deletedPages) : 0;
		uint64		totalCapacity = (uint64) bufferSize * (uint64) livePages;

		st->freeSpace = (totalCapacity > st->usedSpace) ? (totalCapacity - st->usedSpace) : 0;
		st->fillRatio = (livePages > 0 && totalCapacity > 0) ? 100.0 * ((double) st->usedSpace / (double) totalCapacity) : 0.0;
	}
}

PG_FUNCTION_INFO_V1(spgist_stat);
Datum spgist_stat(PG_FUNCTION_ARGS);
Datum
spgist_stat(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = spgist_index_open(relOid);
	SpGistPageStat	st;
	StringInfoData	out;

	gevel_compute_spgist_stat(index, &st);
	spgist_index_close(index);

	initStringInfo(&out);
	appendStringInfo(&out,
			 "totalPages:         %u\n"
			 "deletedPages:       %u\n"
			 "innerPages:         %u\n"
			 "leafPages:          %u\n"
			 "emptyPages:         %u\n"
			 "usedSpace:          %.2f kbytes\n"
			 "usedInnerSpace:     %.2f kbytes\n"
			 "usedLeafSpace:      %.2f kbytes\n"
			 "freeSpace:          %.2f kbytes\n"
			 "fillRatio:          %.2f%%\n"
			 "leafTuples:         " INT64_FORMAT "\n"
			 "innerTuples:        " INT64_FORMAT "\n"
			 "innerAllTheSame:    " INT64_FORMAT "\n"
			 "leafPlaceholders:   " INT64_FORMAT "\n"
			 "innerPlaceholders:  " INT64_FORMAT "\n"
			 "leafRedirects:      " INT64_FORMAT "\n"
			 "innerRedirects:     " INT64_FORMAT,
			 st.totalPages, st.deletedPages, st.innerPages, st.leafPages, st.emptyPages,
			 (double) st.usedSpace / 1024.0,
			 (double) st.usedInnerSpace / 1024.0,
			 (double) st.usedLeafSpace / 1024.0,
			 (double) st.freeSpace / 1024.0,
			 st.fillRatio,
			 st.leafTuples, st.innerTuples, st.nAllTheSame,
			 st.nLeafPlaceholder, st.nInnerPlaceholder,
			 st.nLeafRedirect, st.nInnerRedirect);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

PG_FUNCTION_INFO_V1(spgist_stat_record);
Datum spgist_stat_record(PG_FUNCTION_ARGS);
Datum
spgist_stat_record(PG_FUNCTION_ARGS)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, SPGIST_AM_OID, true);

	foreach(lc, indexes)
	{
		Oid				idxOid = lfirst_oid(lc);
		Relation		index = checkOpenedRelation(index_open(idxOid, NoLock), SPGIST_AM_OID);
		SpGistPageStat	st;
		Datum			values[18];
		bool			nulls[18];

		gevel_compute_spgist_stat(index, &st);
		spgist_index_close(index);

		memset(nulls, false, sizeof(nulls));
		values[0] = ObjectIdGetDatum(idxOid);
		values[1] = Int64GetDatum((int64) st.totalPages);
		values[2] = Int64GetDatum((int64) st.deletedPages);
		values[3] = Int64GetDatum((int64) st.innerPages);
		values[4] = Int64GetDatum((int64) st.leafPages);
		values[5] = Int64GetDatum((int64) st.emptyPages);
		values[6] = Int64GetDatum((int64) st.usedSpace);
		values[7] = Int64GetDatum((int64) st.usedInnerSpace);
		values[8] = Int64GetDatum((int64) st.usedLeafSpace);
		values[9] = Int64GetDatum((int64) st.freeSpace);
		values[10] = Float8GetDatum(st.fillRatio);
		values[11] = Int64GetDatum(st.leafTuples);
		values[12] = Int64GetDatum(st.innerTuples);
		values[13] = Int64GetDatum(st.nAllTheSame);
		values[14] = Int64GetDatum(st.nLeafPlaceholder);
		values[15] = Int64GetDatum(st.nInnerPlaceholder);
		values[16] = Int64GetDatum(st.nLeafRedirect);
		values[17] = Int64GetDatum(st.nInnerRedirect);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	list_free(indexes);
	return (Datum) 0;
}

typedef struct SpGistStackElem
{
	ItemPointerData			iptr;
	int						level;
	struct SpGistStackElem *next;
} SpGistStackElem;

static Oid
resolve_spgist_type(Relation index, SpGistTypeDesc *typedesc)
{
	if (typedesc->type != VOIDOID && OidIsValid(typedesc->type) &&
		get_typtype(typedesc->type) == TYPTYPE_PSEUDO)
	{
		Oid concreteType = INDEX_GET_ATTR(index, 0)->atttypid;

		if (typedesc->type == ANYELEMENTOID ||
			typedesc->type == ANYNONARRAYOID ||
			typedesc->type == ANYCOMPATIBLEOID ||
			typedesc->type == ANYCOMPATIBLENONARRAYOID)
		{
			Oid elemType = get_element_type(concreteType);

			if (OidIsValid(elemType))
				concreteType = elemType;
		}

		typedesc->type = concreteType;
		get_typlenbyval(concreteType, &typedesc->attlen, &typedesc->attbyval);
	}
	return typedesc->type;
}

static Datum
safe_spgist_datum(Datum val, SpGistTypeDesc *typedesc)
{
	if (typedesc->attbyval)
		return val;
	if (typedesc->attlen == -1)
		return PointerGetDatum(PG_DETOAST_DATUM_COPY(val));
	return datumCopy(val, typedesc->attbyval, typedesc->attlen);
}

static inline void
spgist_stack_push(SpGistStackElem **head, Relation index,
				  BlockNumber *totalBlocks, ItemPointer ip, int level)
{
	BlockNumber		blkno;
	SpGistStackElem *e;

	if (!ItemPointerIsValid(ip))
		return;

	blkno = ItemPointerGetBlockNumber(ip);
	if (!gevel_blkno_in_range(index, blkno, totalBlocks))
		return;

	e = (SpGistStackElem *) palloc(sizeof(SpGistStackElem));
	e->iptr = *ip;
	e->level = level;
	e->next = *head;
	*head = e;
}

PG_FUNCTION_INFO_V1(spgist_print);
Datum spgist_print(PG_FUNCTION_ARGS);
Datum
spgist_print(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = spgist_index_open(relOid);
	SpGistState		state;
	int				idx_natts;
	int				natts;
	Oid				prefixType;
	Oid				labelType;
	Oid				leafType;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BufferAccessStrategy strategy;
	BlockNumber		totalBlocks;
	gevel_visited_hash *visited;
	SpGistStackElem *stack = NULL;
	Datum		   *dvalues;
	bool		   *nulls;
	Datum		   *leafDatums = NULL;
	bool		   *leafNulls = NULL;
	MemoryContext	tmpctx;
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	ItemPointerData ipd;
	int				k;

	initSpGistState(&state, index);
	prefixType = resolve_spgist_type(index, &state.attPrefixType);
	labelType = resolve_spgist_type(index, &state.attLabelType);
	leafType = resolve_spgist_type(index, &state.attLeafType);
	idx_natts = index->rd_att->natts;
	natts = 8 + (idx_natts > 1 ? idx_natts - 1 : 0);

	oldcontext = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
	tupdesc = CreateTemplateTupleDesc(natts);
	TupleDescInitEntry(tupdesc, 1, "tid", TIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, 2, "allthesame", BOOLOID, -1, 0);
	TupleDescInitEntry(tupdesc, 3, "node", INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, 4, "level", INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, 5, "tid_pointer", TIDOID, -1, 0);
	TupleDescInitEntry(tupdesc, 6, "prefix",
					   (prefixType == VOIDOID) ? INT4OID : prefixType, -1, 0);
	TupleDescInitEntry(tupdesc, 7, "label",
					   (labelType == VOIDOID) ? INT4OID : labelType, -1, 0);
	TupleDescInitEntry(tupdesc, 8, "leaf",
					   (leafType == VOIDOID) ? INT4OID : leafType, -1, 0);
	for (k = 1; k < idx_natts; k++)
	{
		Form_pg_attribute att = TupleDescAttr(index->rd_att, k);

		TupleDescInitEntry(tupdesc, 8 + k, NameStr(att->attname),
						   att->atttypid, att->atttypmod, att->attndims);
	}
	MemoryContextSwitchTo(oldcontext);

	tupstore = gevel_init_materialized_srf(fcinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks <= SPGIST_ROOT_BLKNO)
	{
		spgist_index_close(index);
		return (Datum) 0;
	}

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(64);
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "spgist_print_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	dvalues = (Datum *) palloc0(natts * sizeof(Datum));
	nulls = (bool *) palloc0(natts * sizeof(bool));
	if (idx_natts > 1)
	{
		leafDatums = (Datum *) palloc(idx_natts * sizeof(Datum));
		leafNulls = (bool *) palloc(idx_natts * sizeof(bool));
	}

	if (totalBlocks > SPGIST_NULL_BLKNO)
	{
		ItemPointerSet(&ipd, SPGIST_NULL_BLKNO, FirstOffsetNumber);
		spgist_stack_push(&stack, index, &totalBlocks, &ipd, 1);
	}
	ItemPointerSet(&ipd, SPGIST_ROOT_BLKNO, FirstOffsetNumber);
	spgist_stack_push(&stack, index, &totalBlocks, &ipd, 1);

	while (stack != NULL)
	{
		SpGistStackElem *e = stack;
		ItemPointerData cur_iptr = e->iptr;
		int				level = e->level;
		BlockNumber		blkno = ItemPointerGetBlockNumber(&cur_iptr);
		OffsetNumber	offset = ItemPointerGetOffsetNumber(&cur_iptr);
		Buffer			buffer;
		Page			page;
		Page			p;
		OffsetNumber	maxoff;

		stack = e->next;
		pfree(e);

		CHECK_FOR_INTERRUPTS();

		if (!gevel_blkno_in_range(index, blkno, &totalBlocks))
			continue;

		buffer = gevel_read_buffer(index, blkno, strategy);
		LockBuffer(buffer, BUFFER_LOCK_SHARE);
		page = BufferGetPage(buffer);

		if (PageIsNew(page) || SpGistPageIsDeleted(page) ||
			offset < FirstOffsetNumber || offset > PageGetMaxOffsetNumber(page))
		{
			UnlockReleaseBuffer(buffer);
			continue;
		}

		memcpy(pageCopy.data, page, BLCKSZ);
		UnlockReleaseBuffer(buffer);

		p = (Page) pageCopy.data;
		maxoff = PageGetMaxOffsetNumber(p);

		if (SpGistPageIsLeaf(p))
		{
			bool			is_root_leaf = SpGistBlockIsRoot(blkno);
			OffsetNumber	cur_off = offset;

			while (cur_off >= FirstOffsetNumber && cur_off <= maxoff)
			{
				ItemId			iid;
				OffsetNumber	next_off = InvalidOffsetNumber;

				if (gevel_visited_mark(visited, GEVEL_SPGIST_VISIT_KEY(blkno, cur_off)))
				{
					if (is_root_leaf)
					{
						cur_off = OffsetNumberNext(cur_off);
						continue;
					}
					break;
				}

				iid = PageGetItemId(p, cur_off);
				if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
				{
					SpGistDeadTuple dt = (SpGistDeadTuple) PageGetItem(p, iid);

					if (dt->tupstate == SPGIST_REDIRECT)
					{
						spgist_stack_push(&stack, index, &totalBlocks, &dt->pointer, level);
					}
					else if (dt->tupstate == SPGIST_LIVE)
					{
						SpGistLeafTuple leafTuple = (SpGistLeafTuple) dt;
						ItemPointerData tup_tid;
						MemoryContext	tupctx;

						MemoryContextReset(tmpctx);
						tupctx = MemoryContextSwitchTo(tmpctx);

						ItemPointerSet(&tup_tid, blkno, cur_off);
						dvalues[0] = PointerGetDatum(&tup_tid);
						nulls[0] = false;
						nulls[1] = true;
						nulls[2] = true;
						dvalues[3] = Int32GetDatum(level);
						nulls[3] = false;
						nulls[4] = true;
						nulls[5] = true;
						nulls[6] = true;

						if (idx_natts > 1)
						{
							spgDeformLeafTuple(leafTuple, state.leafTupDesc,
											   leafDatums, leafNulls,
											   SpGistPageStoresNulls(p));
							if (SpGistPageStoresNulls(p) ||
								state.attLeafType.type == VOIDOID ||
								leafNulls[0])
							{
								dvalues[7] = (Datum) 0;
								nulls[7] = true;
							}
							else
							{
								dvalues[7] = safe_spgist_datum(leafDatums[0],
															   &state.attLeafType);
								nulls[7] = false;
							}

							for (k = 1; k < idx_natts; k++)
							{
								if (leafNulls[k])
								{
									dvalues[7 + k] = (Datum) 0;
									nulls[7 + k] = true;
								}
								else
								{
									Form_pg_attribute att = TupleDescAttr(index->rd_att, k);

									dvalues[7 + k] = safe_index_datum(leafDatums[k], att);
									nulls[7 + k] = false;
								}
							}
						}
						else
						{
							if (SpGistPageStoresNulls(p) || state.attLeafType.type == VOIDOID)
							{
								dvalues[7] = (Datum) 0;
								nulls[7] = true;
							}
							else
							{
								dvalues[7] = safe_spgist_datum(SGLTDATUM(leafTuple, &state),
															   &state.attLeafType);
								nulls[7] = false;
							}
						}

						MemoryContextSwitchTo(tupctx);
						tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);

						if (!is_root_leaf)
							next_off = SGLT_GET_NEXTOFFSET(leafTuple);
					}
				}

				cur_off = is_root_leaf ? OffsetNumberNext(cur_off) : next_off;
			}
		}
		else
		{
			ItemId			iid;
			SpGistDeadTuple dt;
			SpGistInnerTuple innerTuple;
			SpGistNodeTuple node;
			int				i;
			ItemPointerData children_buf[64];
			ItemPointerData *children;
			int				nchildren = 0;

			if (gevel_visited_mark(visited, GEVEL_SPGIST_VISIT_KEY(blkno, offset)))
				continue;

			iid = PageGetItemId(p, offset);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			dt = (SpGistDeadTuple) PageGetItem(p, iid);
			if (dt->tupstate == SPGIST_REDIRECT)
			{
				spgist_stack_push(&stack, index, &totalBlocks, &dt->pointer, level);
				continue;
			}
			if (dt->tupstate != SPGIST_LIVE)
				continue;

			innerTuple = (SpGistInnerTuple) dt;
			children = (innerTuple->nNodes > 64)
						   ? (ItemPointerData *) palloc(sizeof(ItemPointerData) * innerTuple->nNodes)
						   : children_buf;

			SGITITERATE(innerTuple, i, node)
			{
				ItemPointerData tup_tid;
				ItemPointerData ptr_tid;
				MemoryContext	tupctx;

				if (!ItemPointerIsValid(&node->t_tid))
					continue;

				MemoryContextReset(tmpctx);
				tupctx = MemoryContextSwitchTo(tmpctx);

				tup_tid = cur_iptr;
				ptr_tid = node->t_tid;

				dvalues[0] = PointerGetDatum(&tup_tid);
				nulls[0] = false;
				dvalues[1] = BoolGetDatum(innerTuple->allTheSame);
				nulls[1] = false;
				dvalues[2] = Int32GetDatum(i);
				nulls[2] = false;
				dvalues[3] = Int32GetDatum(level);
				nulls[3] = false;
				dvalues[4] = PointerGetDatum(&ptr_tid);
				nulls[4] = false;

				if (innerTuple->prefixSize > 0)
				{
					dvalues[5] = safe_spgist_datum(SGITDATUM(innerTuple, &state),
												   &state.attPrefixType);
					nulls[5] = false;
				}
				else
				{
					dvalues[5] = (Datum) 0;
					nulls[5] = true;
				}

				if (!innerTuple->allTheSame &&
					OidIsValid(state.attLabelType.type) &&
					state.attLabelType.type != VOIDOID &&
					!IndexTupleHasNulls(node))
				{
					dvalues[6] = safe_spgist_datum(SGNTDATUM(node, &state),
												   &state.attLabelType);
					nulls[6] = false;
				}
				else
				{
					dvalues[6] = (Datum) 0;
					nulls[6] = true;
				}

				for (k = 7; k < natts; k++)
				{
					dvalues[k] = (Datum) 0;
					nulls[k] = true;
				}

				MemoryContextSwitchTo(tupctx);
				tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);

				children[nchildren++] = node->t_tid;
			}

			for (k = nchildren - 1; k >= 0; k--)
				spgist_stack_push(&stack, index, &totalBlocks, &children[k], level + 1);

			if (children != children_buf)
				pfree(children);
		}
	}

	if (leafDatums)
	{
		pfree(leafDatums);
		pfree(leafNulls);
	}
	pfree(dvalues);
	pfree(nulls);
	MemoryContextDelete(tmpctx);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
	spgist_index_close(index);
	return (Datum) 0;
}

typedef struct GinPageStat
{
	uint32	totalPages;
	uint32	deletedPages;
	uint32	emptyDataPages;
	uint32	pendingPages;
	uint32	entryPages;
	uint32	dataPages;
	uint32	dataInnerPages;
	uint32	dataLeafPages;
	uint32	entryInnerPages;
	uint32	entryLeafPages;
	uint64	dataInnerFreeSpace;
	uint64	dataLeafFreeSpace;
	uint64	dataInnerTuplesCount;
	uint64	dataLeafIptrsCount;
	uint64	entryInnerFreeSpace;
	uint64	entryLeafFreeSpace;
	uint64	entryInnerTuplesCount;
	uint64	entryLeafTuplesCount;
	uint64	entryPostingSize;
	uint64	entryPostingCount;
	uint64	entryAttrSize;
} GinPageStat;

static void
gevel_compute_gin_statpage(Relation index, GinPageStat *st)
{
	BlockNumber blkno;
	BlockNumber totalBlocks = RelationGetNumberOfBlocks(index);
	BufferAccessStrategy strategy;

	memset(st, 0, sizeof(GinPageStat));

	if (totalBlocks <= GIN_ROOT_BLKNO)
		return;

	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = GIN_ROOT_BLKNO; blkno < totalBlocks; blkno++)
	{
		Buffer		buffer;
		Page		page;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_buffer(index, blkno, strategy);
		LockBuffer(buffer, BUFFER_LOCK_SHARE);

		page = BufferGetPage(buffer);

		if (PageIsNew(page))
		{
			/* Uninitialized page */
		}
		else if (GinPageIsDeleted(page))
		{
			st->deletedPages++;
		}
		else if (GinPageIsList(page))
		{
			st->pendingPages++;
		}
		else if (GinPageIsData(page))
		{
			st->dataPages++;
			if (GinPageIsLeaf(page))
			{
				uint64 nlist;

				st->dataLeafPages++;
				st->dataLeafFreeSpace += PageGetExactFreeSpace(page);
				nlist = ginDataLeafPageCountItems(page);
				if (nlist > 0)
					st->dataLeafIptrsCount += nlist;
				else
					st->emptyDataPages++;
			}
			else
			{
				st->dataInnerPages++;
				st->dataInnerFreeSpace += PageGetExactFreeSpace(page);
				st->dataInnerTuplesCount += GinPageGetOpaque(page)->maxoff;
			}
		}
		else
		{
			IndexTuple itup;
			OffsetNumber i, maxoff;
			bool		is_leaf = GinPageIsLeaf(page);

			maxoff = PageGetMaxOffsetNumber(page);

			st->entryPages++;
			if (is_leaf)
			{
				st->entryLeafPages++;
				st->entryLeafFreeSpace += PageGetExactFreeSpace(page);
			}
			else
			{
				st->entryInnerPages++;
				st->entryInnerFreeSpace += PageGetExactFreeSpace(page);
			}

			for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
			{
				ItemId iid = PageGetItemId(page, i);

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;

				itup = (IndexTuple) PageGetItem(page, iid);

				if (is_leaf)
				{
					st->entryLeafTuplesCount++;
					if (GinIsPostingTree(itup))
					{
						st->entryAttrSize += IndexTupleSize(itup) - IndexInfoFindDataOffset((itup)->t_info);
					}
					else if (GinItupIsCompressed(itup))
					{
						if (GinGetNPosting(itup) > 0)
						{
							GinPostingList *list = (GinPostingList *)GinGetPosting(itup);
							st->entryPostingCount += GinGetNPosting(itup);
							st->entryPostingSize += SizeOfGinPostingList(list);
						}
						st->entryAttrSize += GinGetPostingOffset(itup) - IndexInfoFindDataOffset((itup)->t_info);
					}
					else
					{
						st->entryPostingCount += GinGetNPosting(itup);
						st->entryPostingSize += GinGetNPosting(itup) * sizeof(ItemPointerData);
						st->entryAttrSize += GinGetPostingOffset(itup) - IndexInfoFindDataOffset((itup)->t_info);
					}
				}
				else
				{
					st->entryInnerTuplesCount++;
					st->entryAttrSize += IndexTupleSize(itup) - IndexInfoFindDataOffset((itup)->t_info);
				}
			}
		}

		UnlockReleaseBuffer(buffer);
	}

	FreeAccessStrategy(strategy);
	st->totalPages = totalBlocks - 1;
}

PG_FUNCTION_INFO_V1(gin_statpage);
Datum gin_statpage(PG_FUNCTION_ARGS);
Datum
gin_statpage(PG_FUNCTION_ARGS)
{
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index = gin_index_open(relOid);
	GinPageStat st;
	StringInfoData out;

	gevel_compute_gin_statpage(index, &st);
	gin_index_close(index);

	initStringInfo(&out);
	appendStringInfo(&out,
			 "totalPages:            %u\n"
			 "deletedPages:          %u\n"
			 "emptyDataPages:        %u\n"
			 "pendingPages:          %u\n"
			 "dataPages:             %u\n"
			 "dataInnerPages:        %u\n"
			 "dataLeafPages:         %u\n"
			 "dataInnerFreeSpace:    " UINT64_FORMAT "\n"
			 "dataLeafFreeSpace:     " UINT64_FORMAT "\n"
			 "dataInnerTuplesCount:  " UINT64_FORMAT "\n"
			 "dataLeafIptrsCount:    " UINT64_FORMAT "\n"
			 "entryPages:            %u\n"
			 "entryInnerPages:       %u\n"
			 "entryLeafPages:        %u\n"
			 "entryInnerFreeSpace:   " UINT64_FORMAT "\n"
			 "entryLeafFreeSpace:    " UINT64_FORMAT "\n"
			 "entryInnerTuplesCount: " UINT64_FORMAT "\n"
			 "entryLeafTuplesCount:  " UINT64_FORMAT "\n"
			 "entryPostingSize:      " UINT64_FORMAT "\n"
			 "entryPostingCount:     " UINT64_FORMAT "\n"
			 "entryAttrSize:         " UINT64_FORMAT "\n",
			 st.totalPages,
			 st.deletedPages,
			 st.emptyDataPages,
			 st.pendingPages,
			 st.dataPages,
			 st.dataInnerPages,
			 st.dataLeafPages,
			 st.dataInnerFreeSpace,
			 st.dataLeafFreeSpace,
			 st.dataInnerTuplesCount,
			 st.dataLeafIptrsCount,
			 st.entryPages,
			 st.entryInnerPages,
			 st.entryLeafPages,
			 st.entryInnerFreeSpace,
			 st.entryLeafFreeSpace,
			 st.entryInnerTuplesCount,
			 st.entryLeafTuplesCount,
			 st.entryPostingSize,
			 st.entryPostingCount,
			 st.entryAttrSize
			 );

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

PG_FUNCTION_INFO_V1(gin_statpage_record);
Datum gin_statpage_record(PG_FUNCTION_ARGS);
Datum
gin_statpage_record(PG_FUNCTION_ARGS)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, GIN_AM_OID, true);

	foreach(lc, indexes)
	{
		Oid			idxOid = lfirst_oid(lc);
		Relation	index = checkOpenedRelation(index_open(idxOid, NoLock), GIN_AM_OID);
		GinPageStat st;
		Datum		values[22];
		bool		nulls[22];

		gevel_compute_gin_statpage(index, &st);
		gin_index_close(index);

		memset(nulls, false, sizeof(nulls));
		values[0] = ObjectIdGetDatum(idxOid);
		values[1] = Int64GetDatum((int64) st.totalPages);
		values[2] = Int64GetDatum((int64) st.deletedPages);
		values[3] = Int64GetDatum((int64) st.emptyDataPages);
		values[4] = Int64GetDatum((int64) st.pendingPages);
		values[5] = Int64GetDatum((int64) st.dataPages);
		values[6] = Int64GetDatum((int64) st.dataInnerPages);
		values[7] = Int64GetDatum((int64) st.dataLeafPages);
		values[8] = Int64GetDatum((int64) st.dataInnerFreeSpace);
		values[9] = Int64GetDatum((int64) st.dataLeafFreeSpace);
		values[10] = Int64GetDatum((int64) st.dataInnerTuplesCount);
		values[11] = Int64GetDatum((int64) st.dataLeafIptrsCount);
		values[12] = Int64GetDatum((int64) st.entryPages);
		values[13] = Int64GetDatum((int64) st.entryInnerPages);
		values[14] = Int64GetDatum((int64) st.entryLeafPages);
		values[15] = Int64GetDatum((int64) st.entryInnerFreeSpace);
		values[16] = Int64GetDatum((int64) st.entryLeafFreeSpace);
		values[17] = Int64GetDatum((int64) st.entryInnerTuplesCount);
		values[18] = Int64GetDatum((int64) st.entryLeafTuplesCount);
		values[19] = Int64GetDatum((int64) st.entryPostingSize);
		values[20] = Int64GetDatum((int64) st.entryPostingCount);
		values[21] = Int64GetDatum((int64) st.entryAttrSize);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	list_free(indexes);
	return (Datum) 0;
}

typedef enum {stat, print} TreeCond;
typedef struct
{
	IdxInfo idxInfo;
	IdxStat idxStat;
} BtreeIdxInfo;

/*
 * Depth-first search for btree
 * using for statistic data collection
 * and printing index values by level
 */
static void
btree_deep_search(Relation rel, int level, BlockNumber blk,
				  BtreeIdxInfo *btreeIdxInfo, TreeCond cond,
				  gevel_visited_hash *visited)
{
	Page			page;
	IndexTuple		itup;
	ItemId			iid;
	OffsetNumber	i,
					maxoff;
	BTPageOpaque	opaque;
	Buffer			buffer;
	bool			isLeaf;
	bool			incompleteSplit;
	BlockNumber		nextBlk;

	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (blk == P_NONE || !gevel_blkno_in_range(rel, blk, &btreeIdxInfo->idxInfo.totalBlocks))
		return;

	if (gevel_visited_mark(visited, blk))
		return;

	buffer = gevel_bt_getbuf(rel, blk, btreeIdxInfo->idxInfo.strategy);
	page = (Page) BufferGetPage(buffer);
	opaque = (BTPageOpaque) PageGetSpecialPointer(page);

	if (P_IGNORE(opaque))
	{
		_bt_relbuf(rel, buffer);
		return;
	}

	maxoff = PageGetMaxOffsetNumber(page);
	isLeaf = P_ISLEAF(opaque);
	incompleteSplit = P_INCOMPLETE_SPLIT(opaque) && !P_RIGHTMOST(opaque);
	nextBlk = opaque->btpo_next;

	switch (cond)
	{
		case stat:
		{
			int		exactFree = (int) PageGetExactFreeSpace(page);
			int		used = ((int) BTREE_USABLE_PAGESIZE > exactFree) ? ((int) BTREE_USABLE_PAGESIZE - exactFree) : 0;

			btreeIdxInfo->idxStat.numpages++;
			btreeIdxInfo->idxStat.tuplesize += used;
			btreeIdxInfo->idxStat.totalsize += BLCKSZ;

			if (level > btreeIdxInfo->idxStat.level)
				btreeIdxInfo->idxStat.level = level;

			if (isLeaf)
			{
				btreeIdxInfo->idxStat.numleafpages++;
				btreeIdxInfo->idxStat.leaftuplesize += used;
			}

			for (i = P_FIRSTDATAKEY(opaque); i <= maxoff; i = OffsetNumberNext(i))
			{
				iid = PageGetItemId(page, i);
				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;
				if (isLeaf)
				{
					int npost;

					itup = (IndexTuple) PageGetItem(page, iid);
					npost = BTreeTupleIsPosting(itup) ? BTreeTupleGetNPosting(itup) : 1;
					btreeIdxInfo->idxStat.numleaftuple += npost;
					btreeIdxInfo->idxStat.numtuple += npost;
					if (ItemIdIsDead(iid))
						btreeIdxInfo->idxStat.numinvalidtuple += npost;
				}
				else
				{
					btreeIdxInfo->idxStat.numtuple++;
					if (ItemIdIsDead(iid))
						btreeIdxInfo->idxStat.numinvalidtuple++;
				}
			}
			break;
		}
		case print:
		{
			int		numTuples = 0;

			for (i = P_FIRSTDATAKEY(opaque); i <= maxoff; i = OffsetNumberNext(i))
			{
				iid = PageGetItemId(page, i);
				if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
					numTuples++;
			}

			appendStringInfoSpaces(&btreeIdxInfo->idxInfo.out, level * 4);
			appendStringInfo(&btreeIdxInfo->idxInfo.out, "lvl: %d, blk: %u, numTuples: %d\n",
							 level,
							 blk,
							 numTuples);
			break;
		}
	}

	if (!isLeaf && (level < btreeIdxInfo->idxInfo.maxlevel || btreeIdxInfo->idxInfo.maxlevel < 0))
	{
		BlockNumber *children = NULL;
		int			nchildren = 0;
		int			c;

		if (maxoff >= P_FIRSTDATAKEY(opaque))
			children = (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);

		for (i = P_FIRSTDATAKEY(opaque); i <= maxoff; i = OffsetNumberNext(i))
		{
			iid = PageGetItemId(page, i);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			itup = (IndexTuple) PageGetItem(page, iid);
			children[nchildren++] = BTreeTupleGetDownLink(itup);
		}
		_bt_relbuf(rel, buffer);

		for (c = 0; c < nchildren; c++)
			btree_deep_search(rel, level + 1, children[c], btreeIdxInfo, cond, visited);

		if (children != NULL)
			pfree(children);
	}
	else
	{
		_bt_relbuf(rel, buffer);
	}

	if (incompleteSplit && gevel_blkno_in_range(rel, nextBlk, &btreeIdxInfo->idxInfo.totalBlocks))
		btree_deep_search(rel, level, nextBlk, btreeIdxInfo, cond, visited);
}

static void
gevel_btree_traverse(Relation index, BtreeIdxInfo *btreeIdxInfo, TreeCond cond)
{
	BlockNumber totalBlocks = RelationGetNumberOfBlocks(index);

	btreeIdxInfo->idxInfo.totalBlocks = totalBlocks;
	if (totalBlocks > 0)
	{
		Buffer		rootbuf = _bt_gettrueroot(index);
		BlockNumber rootBlk = P_NONE;

		if (BufferIsValid(rootbuf))
		{
			rootBlk = BufferGetBlockNumber(rootbuf);
			UnlockReleaseBuffer(rootbuf);
		}

		if (rootBlk != P_NONE &&
			gevel_blkno_in_range(index, rootBlk, &btreeIdxInfo->idxInfo.totalBlocks))
		{
			gevel_visited_hash *visited = gevel_visited_init(Min(totalBlocks, 1024));

			btreeIdxInfo->idxInfo.strategy = GetAccessStrategy(BAS_BULKREAD);
			btree_deep_search(index, 0, rootBlk, btreeIdxInfo, cond, visited);
			FreeAccessStrategy(btreeIdxInfo->idxInfo.strategy);
			gevel_visited_free(visited);
		}
	}
}

static void
gevel_compute_btree_stat(Relation index, BtreeIdxInfo *btreeIdxInfo)
{
	memset(btreeIdxInfo, 0, sizeof(BtreeIdxInfo));
	btreeIdxInfo->idxInfo.maxlevel = -1;
	gevel_btree_traverse(index, btreeIdxInfo, stat);
}

/*
 * Print some statistic about btree index
 * This function shows information for live pages only
 * and do not shows information about deleting pages
 *
 * SELECT btree_stat(INDEXNAME);
 */
PG_FUNCTION_INFO_V1(btree_stat);
Datum btree_stat(PG_FUNCTION_ARGS);
Datum
btree_stat(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = btree_index_open(relOid);
	BtreeIdxInfo	btreeIdxInfo;

	gevel_compute_btree_stat(index, &btreeIdxInfo);
	btree_index_close(index);

	PG_RETURN_TEXT_P(gevel_format_idx_stat(&btreeIdxInfo.idxStat));
}

PG_FUNCTION_INFO_V1(btree_stat_record);
Datum btree_stat_record(PG_FUNCTION_ARGS);
Datum
btree_stat_record(PG_FUNCTION_ARGS)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, BTREE_AM_OID, true);

	foreach(lc, indexes)
	{
		Oid				idxOid = lfirst_oid(lc);
		Relation		index = checkOpenedRelation(index_open(idxOid, NoLock), BTREE_AM_OID);
		BtreeIdxInfo	btreeIdxInfo;

		gevel_compute_btree_stat(index, &btreeIdxInfo);
		btree_index_close(index);
		gevel_put_idx_stat_record(rsinfo, idxOid, &btreeIdxInfo.idxStat);
	}

	list_free(indexes);
	return (Datum) 0;
}

/*
 * Show index elements for btree from root to MAXLEVEL
 * SELECT btree_tree(INDEXNAME[, MAXLEVEL]);
 */
PG_FUNCTION_INFO_V1(btree_tree);
Datum btree_tree(PG_FUNCTION_ARGS);
Datum
btree_tree(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = btree_index_open(relOid);
	BtreeIdxInfo	btreeIdxInfo;

	/*
	 * If MAXLEVEL is not used in SELECT btree_tree(INDEXNAME),
	 * info.maxlevel is set to -1.
	 * If MAXLEVEL is used in btree_tree call, set info.maxlevel = MAXLEVEL.
	 */
	memset(&btreeIdxInfo.idxStat, 0, sizeof(IdxStat));
	btreeIdxInfo.idxInfo.maxlevel = (PG_NARGS() > 1) ? PG_GETARG_INT32(1) : -1;
	initStringInfo(&btreeIdxInfo.idxInfo.out);

	gevel_btree_traverse(index, &btreeIdxInfo, print);
	btree_index_close(index);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&btreeIdxInfo.idxInfo.out));
}

/*
 * Print objects stored in btree tuples
 * works only if objects in index have textual representation
 * select * from btree_print(INDEXNAME)
 *		as t(level int, valid bool, a box) where level =1;
 */
PG_FUNCTION_INFO_V1(btree_print);
Datum btree_print(PG_FUNCTION_ARGS);
Datum
btree_print(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index;
	bool			include_tids = false;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BlockNumber		totalBlocks;
	Buffer			rootbuf;
	BlockNumber		rootBlk = P_NONE;
	int				idx_natts;
	int				out_natts;
	Datum		   *dvalues;
	bool		   *nulls;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited;
	MemoryContext	tmpctx;
	GevelPrintStackElem *stack;
	int				stack_len = 0;
	int				stack_cap = 64;

	index = btree_index_open(relOid);
	tupdesc = gevel_build_tree_print_tupdesc(index, rsinfo, &include_tids);
	tupstore = gevel_init_materialized_srf(fcinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks == 0)
	{
		btree_index_close(index);
		return (Datum) 0;
	}

	rootbuf = _bt_gettrueroot(index);
	if (BufferIsValid(rootbuf))
	{
		rootBlk = BufferGetBlockNumber(rootbuf);
		UnlockReleaseBuffer(rootbuf);
	}
	if (rootBlk == P_NONE || !gevel_blkno_in_range(index, rootBlk, &totalBlocks))
	{
		btree_index_close(index);
		return (Datum) 0;
	}

	idx_natts = index->rd_att->natts;
	out_natts = idx_natts + (include_tids ? 4 : 2);
	dvalues = (Datum *) palloc(out_natts * sizeof(Datum));
	nulls = (bool *) palloc(out_natts * sizeof(bool));
	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(totalBlocks, 1024));
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "btree_print_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	stack = (GevelPrintStackElem *) palloc(sizeof(GevelPrintStackElem) * stack_cap);

	if (!gevel_visited_mark(visited, rootBlk))
		gevel_print_stack_push(&stack, &stack_len, &stack_cap,
							   rootBlk, 1, InvalidXLogRecPtr);

	while (stack_len > 0)
	{
		GevelPrintStackElem cur = stack[--stack_len];
		Buffer				buffer;
		Page				page;
		PGAlignedBlock		pageCopy;
		Page				p;
		BTPageOpaque		opaque;
		OffsetNumber		maxoff;
		OffsetNumber		off;
		bool				isLeaf;
		bool				incompleteSplit;
		BlockNumber			nextBlk;
		BlockNumber			children_buf[256];
		BlockNumber		   *children = NULL;
		int					nchildren = 0;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_bt_getbuf(index, cur.blk, strategy);
		page = BufferGetPage(buffer);
		opaque = (BTPageOpaque) PageGetSpecialPointer(page);

		if (P_IGNORE(opaque))
		{
			_bt_relbuf(index, buffer);
			continue;
		}

		memcpy(pageCopy.data, page, BLCKSZ);
		_bt_relbuf(index, buffer);

		p = (Page) pageCopy.data;
		opaque = (BTPageOpaque) PageGetSpecialPointer(p);
		maxoff = PageGetMaxOffsetNumber(p);
		isLeaf = P_ISLEAF(opaque);
		incompleteSplit = P_INCOMPLETE_SPLIT(opaque) && !P_RIGHTMOST(opaque);
		nextBlk = opaque->btpo_next;

		if (!isLeaf && maxoff >= P_FIRSTDATAKEY(opaque))
			children = (maxoff <= (OffsetNumber) lengthof(children_buf))
							? children_buf
							: (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);

		for (off = P_FIRSTDATAKEY(opaque); off <= maxoff; off = OffsetNumberNext(off))
		{
			ItemId			iid = PageGetItemId(p, off);
			IndexTuple		ituple;
			BlockNumber		downlink = InvalidBlockNumber;
			int				tup_natts;
			int				npost;
			int				pidx;
			MemoryContext	oldcontext;

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			ituple = (IndexTuple) PageGetItem(p, iid);
			if (!isLeaf)
			{
				downlink = BTreeTupleGetDownLink(ituple);
				if (downlink != P_NONE && gevel_blkno_in_range(index, downlink, &totalBlocks))
					children[nchildren++] = downlink;
			}

			MemoryContextReset(tmpctx);
			oldcontext = MemoryContextSwitchTo(tmpctx);

			dvalues[0] = Int32GetDatum(cur.level);
			nulls[0] = false;
			dvalues[1] = BoolGetDatum(!ItemIdIsDead(iid));
			nulls[1] = false;

			tup_natts = BTreeTupleGetNAtts(ituple, index);
			gevel_extract_index_attrs(index, ituple, tup_natts, false,
									  dvalues + 2, nulls + 2);
			MemoryContextSwitchTo(oldcontext);

			npost = (isLeaf && BTreeTupleIsPosting(ituple))
						? BTreeTupleGetNPosting(ituple)
						: 1;

			if (include_tids)
			{
				int				base = idx_natts + 2;
				ItemPointerData tup_tid;
				ItemPointerData target_tid;

				ItemPointerSet(&tup_tid, cur.blk, off);
				dvalues[base] = PointerGetDatum(&tup_tid);
				nulls[base] = false;
				dvalues[base + 1] = PointerGetDatum(&target_tid);
				nulls[base + 1] = false;

				if (!isLeaf)
				{
					ItemPointerSet(&target_tid, downlink, 0);
					tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);
				}
				else if (BTreeTupleIsPosting(ituple))
				{
					for (pidx = 0; pidx < npost; pidx++)
					{
						target_tid = *BTreeTupleGetPostingN(ituple, pidx);
						tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);
					}
				}
				else
				{
					target_tid = ituple->t_tid;
					tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);
				}
			}
			else
			{
				for (pidx = 0; pidx < npost; pidx++)
					tuplestore_putvalues(tupstore, rsinfo->setDesc, dvalues, nulls);
			}
		}

		/* Push incomplete split sibling first, then children in reverse for left-to-right DFS */
		if (incompleteSplit && gevel_blkno_in_range(index, nextBlk, &totalBlocks) &&
			!gevel_visited_mark(visited, nextBlk))
			gevel_print_stack_push(&stack, &stack_len, &stack_cap,
								   nextBlk, cur.level, InvalidXLogRecPtr);

		if (children != NULL)
		{
			int c;

			for (c = nchildren - 1; c >= 0; c--)
			{
				if (!gevel_visited_mark(visited, children[c]))
					gevel_print_stack_push(&stack, &stack_len, &stack_cap,
										   children[c], cur.level + 1, InvalidXLogRecPtr);
			}
			if (children != children_buf)
				pfree(children);
		}
	}

	pfree(stack);
	pfree(dvalues);
	pfree(nulls);
	MemoryContextDelete(tmpctx);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
	btree_index_close(index);
	return (Datum) 0;
}

typedef struct BrinPageStat
{
	uint32	numRevmapPages;
	uint32	numTuples;
	uint32	numUnsummarizedRanges;
	uint32	numRegularPages;
	uint64	freeSpace;
	uint64	usedSpace;
} BrinPageStat;

static void
gevel_compute_brin_stat(Relation heapRel, Relation index, BrinPageStat *st)
{
	BlockNumber startBlk;
	BlockNumber heapNumBlocks;
	BlockNumber pagesPerRange;
	BrinRevmap *revmap;
	Buffer		buf;
	BufferAccessStrategy strategy;

	memset(st, 0, sizeof(BrinPageStat));

	revmap = GEVEL_BRIN_REVMAP_INIT(index, &pagesPerRange);
	strategy = GetAccessStrategy(BAS_BULKREAD);

	/* Count physical revmap and regular pages without double-counting */
	{
		BlockNumber indexNumBlocks = RelationGetNumberOfBlocks(index);
		BlockNumber blkno;

		for (blkno = 1; blkno < indexNumBlocks; blkno++)
		{
			Buffer	idxBuf;
			Page	idxPage;

			CHECK_FOR_INTERRUPTS();

			idxBuf = gevel_read_buffer(index, blkno, strategy);
			LockBuffer(idxBuf, BUFFER_LOCK_SHARE);
			idxPage = BufferGetPage(idxBuf);

			if (!PageIsNew(idxPage))
			{
				if (BRIN_IS_REVMAP_PAGE(idxPage))
					st->numRevmapPages++;
				else if (BRIN_IS_REGULAR_PAGE(idxPage))
				{
					st->numRegularPages++;
					st->freeSpace += PageGetFreeSpace(idxPage);
				}
			}

			UnlockReleaseBuffer(idxBuf);
		}
	}

	/* Determine range of pages to process */
	heapNumBlocks = RelationGetNumberOfBlocks(heapRel);
	startBlk = 0;
	buf = InvalidBuffer;

	/* Scan the revmap for tuple counts, unsummarized ranges, and used space */
	for (; startBlk < heapNumBlocks; )
	{
		BrinTuple  *tup;
		OffsetNumber off;
		Size		tupSize = 0;

		CHECK_FOR_INTERRUPTS();

		/* Get on-disk tuple */
		tup = GEVEL_BRIN_GET_TUPLE(revmap, startBlk, &buf, &off, &tupSize,
								   BUFFER_LOCK_SHARE);

		if (tup)
		{
			st->numTuples++;
			st->usedSpace += MAXALIGN(tupSize);
			if (BufferIsValid(buf))
				LockBuffer(buf, BUFFER_LOCK_UNLOCK);
		}
		else
			/* Unsummarized heap page range */
			st->numUnsummarizedRanges++;

		if (heapNumBlocks - startBlk <= pagesPerRange)
			break;
		startBlk += pagesPerRange;
	}

	if (BufferIsValid(buf))
		ReleaseBuffer(buf);

	FreeAccessStrategy(strategy);
	brinRevmapTerminate(revmap);
}

/*
 * Print some statistic about brin index
 * SELECT brin_stat(INDEXNAME);
 */
PG_FUNCTION_INFO_V1(brin_stat);
Datum brin_stat(PG_FUNCTION_ARGS);
Datum
brin_stat(PG_FUNCTION_ARGS)
{
	Oid			indexOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	Relation	heapRel;
	BrinPageStat st;
	StringInfoData out;

	gevel_open_heap_and_index(indexOid, BRIN_AM_OID, &heapRel, &index);

	gevel_compute_brin_stat(heapRel, index, &st);

	brin_index_close(index);
	table_close(heapRel, AccessShareLock);

	initStringInfo(&out);
	appendStringInfo(&out,
		"Number of revmap pages:        %u\n"
		"Number of unsummarized ranges: %u\n"
		"Number of regular pages:       %u\n"
		"Number of tuples:              %u\n"
		"Used space:                    "UINT64_FORMAT" bytes\n"
		"Free space:                    "UINT64_FORMAT" bytes\n",
		st.numRevmapPages,
		st.numUnsummarizedRanges,
		st.numRegularPages,
		st.numTuples,
		st.usedSpace,
		st.freeSpace
		);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

PG_FUNCTION_INFO_V1(brin_stat_record);
Datum brin_stat_record(PG_FUNCTION_ARGS);
Datum
brin_stat_record(PG_FUNCTION_ARGS)
{
	Oid				rootOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	List		   *indexes;
	ListCell	   *lc;

	InitMaterializedSRF(fcinfo, 0);
	indexes = gevel_resolve_target_indexes(rootOid, BRIN_AM_OID, false);

	foreach(lc, indexes)
	{
		Oid				idxOid = lfirst_oid(lc);
		Relation		heapRel;
		Relation		index;
		BrinPageStat	st;
		Datum			values[7];
		bool			nulls[7];

		if (!OidIsValid(IndexGetRelation(idxOid, true)))
			continue;

		gevel_open_heap_and_index(idxOid, BRIN_AM_OID, &heapRel, &index);

		gevel_compute_brin_stat(heapRel, index, &st);

		brin_index_close(index);
		table_close(heapRel, AccessShareLock);

		memset(nulls, false, sizeof(nulls));
		values[0] = ObjectIdGetDatum(idxOid);
		values[1] = Int64GetDatum((int64) st.numRevmapPages);
		values[2] = Int64GetDatum((int64) st.numUnsummarizedRanges);
		values[3] = Int64GetDatum((int64) st.numRegularPages);
		values[4] = Int64GetDatum((int64) st.numTuples);
		values[5] = Int64GetDatum((int64) st.usedSpace);
		values[6] = Int64GetDatum((int64) st.freeSpace);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	list_free(indexes);
	return (Datum) 0;
}

/*
 * Format already-deformed BRIN column summary values into buf using pre-cached outfuncs.
 */
static void
format_brin_memtuple_values(StringInfo buf, BrinDesc *bdesc, FmgrInfo *outfuncs,
							BrinMemTuple *dtup)
{
	int col;
	int idx = 0;

	appendStringInfoChar(buf, '{');
	for (col = 0; col < bdesc->bd_tupdesc->natts; col++)
	{
		BrinValues *bval = &dtup->bt_columns[col];
		BrinOpcInfo *opcinfo = bdesc->bd_info[col];

		if (col > 0)
			appendStringInfoString(buf, ", ");

		if (bval->bv_allnulls)
		{
			appendStringInfoString(buf, "all nulls");
			idx += opcinfo->oi_nstored;
		}
		else
		{
			int j;

			appendStringInfoChar(buf, '[');
			for (j = 0; j < opcinfo->oi_nstored; j++)
			{
				char *valstr;

				if (j > 0)
					appendStringInfoString(buf, ", ");
				valstr = OutputFunctionCall(&outfuncs[idx++], bval->bv_values[j]);
				appendStringInfoString(buf, valstr);
				pfree(valstr);
			}
			if (bval->bv_hasnulls)
				appendStringInfoString(buf, "; has nulls");
			appendStringInfoChar(buf, ']');
		}
	}
	appendStringInfoChar(buf, '}');
}

static void
gevel_brin_print_internal(Oid indexOid, ReturnSetInfo *rsinfo, StringInfo text_out)
{
	Relation		index;
	Relation		heapRel;
	BlockNumber		heapBlk;
	BlockNumber		numBlocks;
	BlockNumber		pagesPerRange;
	BrinRevmap	   *revmap;
	BrinDesc	   *bdesc;
	BrinMemTuple   *dtup;
	FmgrInfo	   *outfuncs = NULL;
	Buffer			buf = InvalidBuffer;
	StringInfoData	vals;

	gevel_open_heap_and_index(indexOid, BRIN_AM_OID, &heapRel, &index);

	numBlocks = RelationGetNumberOfBlocks(heapRel);
	revmap = GEVEL_BRIN_REVMAP_INIT(index, &pagesPerRange);
	bdesc = brin_build_desc(index);
	dtup = brin_new_memtuple(bdesc);

	if (bdesc->bd_totalstored > 0)
	{
		int col;
		int idx = 0;

		outfuncs = (FmgrInfo *) palloc(sizeof(FmgrInfo) * bdesc->bd_totalstored);
		for (col = 0; col < bdesc->bd_tupdesc->natts; col++)
		{
			BrinOpcInfo *opcinfo = bdesc->bd_info[col];
			int			 j;

			for (j = 0; j < opcinfo->oi_nstored; j++)
			{
				Oid		typoid = opcinfo->oi_typcache[j]->type_id;
				Oid		typoutput;
				bool	typisvarlena;

				getTypeOutputInfo(typoid, &typoutput, &typisvarlena);
				fmgr_info(typoutput, &outfuncs[idx++]);
			}
		}
	}

	initStringInfo(&vals);

	for (heapBlk = 0; heapBlk < numBlocks; )
	{
		BlockNumber		rangePages;
		BrinTuple	   *tup;
		OffsetNumber	off = InvalidOffsetNumber;
		Size			tupSize = 0;

		CHECK_FOR_INTERRUPTS();

		if (numBlocks - heapBlk < pagesPerRange)
			rangePages = numBlocks - heapBlk;
		else
			rangePages = pagesPerRange;

		tup = GEVEL_BRIN_GET_TUPLE(revmap, heapBlk, &buf, &off, &tupSize,
								   BUFFER_LOCK_SHARE);

		if (tup)
		{
			bool		is_placeholder = BrinTupleIsPlaceholder(tup);
			bool		is_empty = BrinTupleIsEmptyRange(tup);
			BlockNumber	tup_blkno = BufferGetBlockNumber(buf);

			if (!is_placeholder && !is_empty)
				brin_deform_tuple(bdesc, tup, dtup);

			/* Release buffer content lock before running type output functions or tuplestore I/O */
			if (BufferIsValid(buf))
				LockBuffer(buf, BUFFER_LOCK_UNLOCK);

			resetStringInfo(&vals);
			if (is_placeholder || is_empty)
			{
				if (rsinfo == NULL)
					appendStringInfoString(&vals, "-");
			}
			else
			{
				format_brin_memtuple_values(&vals, bdesc, outfuncs, dtup);
			}

			if (rsinfo != NULL)
			{
				ItemPointerData tup_tid;
				Datum			values[8];
				bool			nulls[8];
				text		   *val_text = NULL;

				memset(nulls, false, sizeof(nulls));
				values[0] = Int64GetDatum((int64) heapBlk);
				values[1] = Int64GetDatum((int64) (heapBlk + rangePages - 1));
				ItemPointerSet(&tup_tid, tup_blkno, off);
				values[2] = BoolGetDatum(true);
				values[3] = PointerGetDatum(&tup_tid);
				values[4] = Int32GetDatum((int32) tupSize);
				values[5] = BoolGetDatum(is_placeholder);
				values[6] = BoolGetDatum(is_empty);

				if (is_placeholder || is_empty)
				{
					values[7] = (Datum) 0;
					nulls[7] = true;
				}
				else
				{
					val_text = cstring_to_text_with_len(vals.data, vals.len);
					values[7] = PointerGetDatum(val_text);
				}

				tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
				if (val_text)
					pfree(val_text);
			}
			else
			{
				appendStringInfo(text_out,
								 "Start block: %u; end block: %u; summarized: yes; tid: (%u,%u); size: %zu; placeholder: %s; empty: %s; values: %s\n",
								 heapBlk,
								 heapBlk + rangePages - 1,
								 tup_blkno,
								 off,
								 tupSize,
								 is_placeholder ? "true" : "false",
								 is_empty ? "true" : "false",
								 vals.data);
			}
		}
		else
		{
			if (rsinfo != NULL)
			{
				Datum	values[8];
				bool	nulls[8];

				memset(nulls, false, sizeof(nulls));
				values[0] = Int64GetDatum((int64) heapBlk);
				values[1] = Int64GetDatum((int64) (heapBlk + rangePages - 1));
				values[2] = BoolGetDatum(false);
				nulls[3] = true;
				nulls[4] = true;
				nulls[5] = true;
				nulls[6] = true;
				nulls[7] = true;

				tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
			}
			else
			{
				appendStringInfo(text_out,
								 "Start block: %u; end block: %u; summarized: no\n",
								 heapBlk,
								 heapBlk + rangePages - 1);
			}
		}

		if (numBlocks - heapBlk <= pagesPerRange)
			break;
		heapBlk += pagesPerRange;
	}

	pfree(vals.data);
	if (outfuncs)
		pfree(outfuncs);
	if (BufferIsValid(buf))
		ReleaseBuffer(buf);

	MemoryContextDelete(dtup->bt_context);
	pfree(dtup);
	brin_free_desc(bdesc);
	brinRevmapTerminate(revmap);
	brin_index_close(index);
	table_close(heapRel, AccessShareLock);
}

/*
 * Print BRIN page range summary status and decoded tuples from revmap
 */
PG_FUNCTION_INFO_V1(brin_print);
Datum brin_print(PG_FUNCTION_ARGS);
Datum
brin_print(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	StringInfoData	out;

	initStringInfo(&out);
	gevel_brin_print_internal(indexOid, NULL, &out);
	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

PG_FUNCTION_INFO_V1(brin_print_record);
Datum brin_print_record(PG_FUNCTION_ARGS);
Datum
brin_print_record(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	gevel_brin_print_internal(indexOid, rsinfo, NULL);
	return (Datum) 0;
}
