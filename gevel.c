#include "postgres.h"

#ifndef WIN32
#include <sys/socket.h>			/* AF_INET, used by utils/inet.h */
#endif

#include "access/brin_internal.h"
#include "access/brin_page.h"
#include "access/brin_revmap.h"
#include "access/brin_tuple.h"
#include "access/genam.h"
#include "access/gin_private.h"
#include "access/gist_private.h"
#include "access/nbtree.h"
#include "access/relation.h"
#include "access/skey.h"
#include "access/spgist_private.h"
#include "access/table.h"
#include "catalog/index.h"
#include "catalog/namespace.h"
#include "catalog/pg_am.h"
#include "catalog/pg_inherits.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type.h"
#include "commands/defrem.h"
#include "fmgr.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "nodes/tidbitmap.h"
#include "storage/bufmgr.h"
#include "storage/lmgr.h"
#include "tsearch/ts_utils.h"
#include "utils/builtins.h"
#include "utils/datum.h"
#include "utils/fmgroids.h"
#include "utils/inet.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"
#include "utils/varlena.h"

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
	gevel_vset_destroy(set);
}

#define GEVEL_SPGIST_VISIT_KEY(blkno, off) \
	((((uint64) (blkno)) << 16) | (uint64) (off))

/*
 * SP-GiST visited set keyed on (block, offset, page LSN): slots are reused
 * immediately, so under concurrent inserts a slot already seen may hold a
 * different tuple later.  The LSN tells them apart.
 */
typedef struct GevelSlotKey
{
	uint64		slot;
	XLogRecPtr	lsn;
} GevelSlotKey;

typedef struct GevelSlotEntry
{
	GevelSlotKey key;
	char		status;
} GevelSlotEntry;

#define SH_PREFIX				gevel_sset
#define SH_ELEMENT_TYPE			GevelSlotEntry
#define SH_KEY_TYPE				GevelSlotKey
#define SH_KEY					key
#define SH_HASH_KEY(tb, k)		gevel_hash_u64((k).slot ^ ((uint64) (k).lsn * UINT64CONST(0x9e3779b97f4a7c15)))
#define SH_EQUAL(tb, a, b)		((a).slot == (b).slot && (a).lsn == (b).lsn)
#define SH_SCOPE				static inline
#define SH_DECLARE
#define SH_DEFINE
#include "lib/simplehash.h"

static bool
gevel_slot_mark(gevel_sset_hash *set, BlockNumber blkno, OffsetNumber off, XLogRecPtr lsn)
{
	GevelSlotKey key;
	bool		found;

	key.slot = GEVEL_SPGIST_VISIT_KEY(blkno, off);
	key.lsn = lsn;
	gevel_sset_insert(set, key, &found);
	return found;
}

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
gevel_copy_datum(Datum val, bool typbyval, int16 typlen)
{
	if (typbyval)
		return val;
	if (typlen == -1)
		return PointerGetDatum(PG_DETOAST_DATUM_COPY(val));
	return datumCopy(val, typbyval, typlen);
}

static void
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

typedef struct
{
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

typedef struct
{
	BlockNumber		blk;
	int				level;
	OffsetNumber	coff;
	XLogRecPtr		parent_lsn;
} GevelBlockStackElem;

typedef struct
{
	GevelBlockStackElem *elems;
	int					 len;
	int					 cap;
} GevelBlockStack;

static inline bool
gevel_blkno_in_range(Relation rel, BlockNumber blk, BlockNumber *totalBlocks)
{
	if (!BlockNumberIsValid(blk))
		return false;
	if (blk >= *totalBlocks)
		*totalBlocks = RelationGetNumberOfBlocks(rel);
	return blk < *totalBlocks;
}

static inline void
gevel_stack_init(GevelBlockStack *s, int initial_cap)
{
	s->len = 0;
	s->cap = initial_cap;
	s->elems = (GevelBlockStackElem *) palloc(sizeof(GevelBlockStackElem) * initial_cap);
}

static inline void
gevel_stack_free(GevelBlockStack *s)
{
	pfree(s->elems);
}

static inline void
gevel_stack_push(GevelBlockStack *s, BlockNumber blk, int level,
				 OffsetNumber coff, XLogRecPtr parent_lsn)
{
	if (s->len == s->cap)
	{
		s->cap *= 2;
		s->elems = (GevelBlockStackElem *) repalloc(s->elems,
													sizeof(GevelBlockStackElem) * s->cap);
	}
	s->elems[s->len].blk = blk;
	s->elems[s->len].level = level;
	s->elems[s->len].coff = coff;
	s->elems[s->len].parent_lsn = parent_lsn;
	s->len++;
}

static inline void
gevel_stack_push_unvisited(GevelBlockStack *s, gevel_visited_hash *visited,
						   Relation rel, BlockNumber *totalBlocks,
						   BlockNumber blk, int level,
						   OffsetNumber coff, XLogRecPtr parent_lsn)
{
	if (gevel_blkno_in_range(rel, blk, totalBlocks) &&
		!gevel_visited_mark(visited, blk))
		gevel_stack_push(s, blk, level, coff, parent_lsn);
}

static inline void
gevel_stack_push_children(GevelBlockStack *s, gevel_visited_hash *visited,
						  Relation rel, BlockNumber *totalBlocks,
						  const BlockNumber *children,
						  const OffsetNumber *child_offs, int nchildren,
						  int child_level, XLogRecPtr parent_lsn)
{
	int			c;

	for (c = nchildren - 1; c >= 0; c--)
		gevel_stack_push_unvisited(s, visited, rel, totalBlocks,
								   children[c], child_level,
								   child_offs ? child_offs[c] : 0,
								   parent_lsn);
}

static inline bool
gevel_gist_should_follow_right(BlockNumber blk, Page page, XLogRecPtr parent_lsn)
{
	if (GistFollowRight(page))
		return true;
	if (blk != GIST_ROOT_BLKNO &&
		!XLogRecPtrIsInvalid(parent_lsn) &&
		parent_lsn < GistPageGetNSN(page))
		return true;
	return false;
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

static Buffer
gevel_read_lock_buffer(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy)
{
	Buffer		buf = ReadBufferExtended(rel, MAIN_FORKNUM, blkno, RBM_NORMAL, strategy);

	LockBuffer(buf, BUFFER_LOCK_SHARE);
	return buf;
}

static Buffer
gevel_bt_getbuf(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy)
{
	Buffer		buf = gevel_read_lock_buffer(rel, blkno, strategy);

	_bt_checkpage(rel, buf);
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

static Oid
gevel_resolve_index_oid(PG_FUNCTION_ARGS)
{
	Oid argtype;

	gevel_require_superuser();

	argtype = get_fn_expr_argtype(fcinfo->flinfo, 0);
	if (!OidIsValid(argtype) && OidIsValid(fcinfo->flinfo->fn_oid))
	{
		HeapTuple	proctup = SearchSysCache1(PROCOID,
											  ObjectIdGetDatum(fcinfo->flinfo->fn_oid));

		if (HeapTupleIsValid(proctup))
		{
			Form_pg_proc procform = (Form_pg_proc) GETSTRUCT(proctup);

			if (procform->pronargs >= 1)
				argtype = procform->proargtypes.values[0];
			ReleaseSysCache(proctup);
		}
	}

	if (argtype == REGCLASSOID)
	{
		Oid			relOid = PG_GETARG_OID(0);

		if (!SearchSysCacheExists1(RELOID, ObjectIdGetDatum(relOid)))
			ereport(ERROR,
					(errcode(ERRCODE_UNDEFINED_TABLE),
					 errmsg("relation with OID %u does not exist", relOid)));
		return relOid;
	}
	if (argtype != TEXTOID)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("could not determine argument type for gevel function")));

	{
		text	   *name = PG_GETARG_TEXT_PP(0);
		List	   *relname_list = textToQualifiedNameList(name);
		RangeVar   *relvar = makeRangeVarFromNameList(relname_list);
		Oid			relOid = RangeVarGetRelid(relvar, NoLock, false);

		PG_FREE_IF_COPY(name, 0);
		return relOid;
	}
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

static Relation
gevel_index_open(Oid relOid, Oid expectedAmOid)
{
	return gevel_validate_index(index_open(relOid, AccessShareLock),
								NULL, expectedAmOid, false);
}

#define gevel_index_close(r)	index_close((r), AccessShareLock)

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

static void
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

typedef void (*GevelStatRecordEmitFn)(ReturnSetInfo *rsinfo, Relation heapRel,
									  Relation index, Oid idxOid);

static Datum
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

typedef struct
{
	Relation				index;
	TupleDesc				tupdesc;
	Tuplestorestate		   *tupstore;
	bool					include_tids;
	int						idx_natts;
	BlockNumber				totalBlocks;
	Datum				   *dvalues;
	bool				   *nulls;
	MemoryContext			tmpctx;
} GevelTreePrintCtx;

static bool
gevel_tree_print_begin(PG_FUNCTION_ARGS, Oid amOid, GevelTreePrintCtx *ctx)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	int				out_natts;

	memset(ctx, 0, sizeof(*ctx));
	ctx->index = gevel_index_open(relOid, amOid);
	ctx->tupdesc = gevel_build_tree_print_tupdesc(ctx->index, rsinfo, &ctx->include_tids);
	ctx->tupstore = gevel_init_materialized_srf(rsinfo, ctx->tupdesc);
	ctx->totalBlocks = RelationGetNumberOfBlocks(ctx->index);

	if (ctx->totalBlocks == 0)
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

static void
gevel_tree_print_end(GevelTreePrintCtx *ctx)
{
	pfree(ctx->dvalues);
	pfree(ctx->nulls);
	MemoryContextDelete(ctx->tmpctx);
	gevel_index_close(ctx->index);
}

/* ================================================================
 * GiST inspection functions
 * ================================================================ */

/*
 * Depth-first walk for GiST statistics collection (stat_out != NULL)
 * and tree structure dump (tree_out != NULL).
 */
static void
gevel_gist_walk(Relation index, int maxlevel, IdxStat *stat_out, StringInfo tree_out)
{
	BlockNumber			 totalBlocks = RelationGetNumberOfBlocks(index);
	BufferAccessStrategy strategy;
	gevel_visited_hash	*visited;
	GevelBlockStack		 stack;

	if (stat_out != NULL)
		memset(stat_out, 0, sizeof(IdxStat));

	if (totalBlocks == 0)
		return;

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(totalBlocks, 1024));
	gevel_stack_init(&stack, 64);
	gevel_stack_push_unvisited(&stack, visited, index, &totalBlocks,
							   GIST_ROOT_BLKNO, 0, 0, InvalidXLogRecPtr);

	while (stack.len > 0)
	{
		GevelBlockStackElem cur = stack.elems[--stack.len];
		Buffer				buffer;
		Page				page;
		OffsetNumber		i,
							maxoff;
		int					exactFree;
		int					freeSpace = 0;
		int					used;
		int					validTuples = 0;
		BlockNumber			rightlink;
		XLogRecPtr			page_lsn;
		bool				followRight;
		bool				isLeaf;
		bool				descend;
		BlockNumber			child_blks_buf[256];
		OffsetNumber		child_offs_buf[256];
		BlockNumber		   *child_blks = NULL;
		OffsetNumber	   *child_offs = NULL;
		int					nchildren = 0;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_lock_buffer(index, cur.blk, strategy);
		page = (Page) BufferGetPage(buffer);

		if (PageIsNew(page) || GistPageIsDeleted(page))
		{
			UnlockReleaseBuffer(buffer);
			continue;
		}

		maxoff = PageGetMaxOffsetNumber(page);
		exactFree = (int) PageGetExactFreeSpace(page);
		used = ((int) GIST_USABLE_PAGESIZE > exactFree)
				   ? ((int) GIST_USABLE_PAGESIZE - exactFree)
				   : 0;
		if (tree_out != NULL)
			freeSpace = (int) PageGetFreeSpace(page);
		rightlink = GistPageGetOpaque(page)->rightlink;
		page_lsn = PageGetLSN(page);
		followRight = gevel_gist_should_follow_right(cur.blk, page, cur.parent_lsn);
		isLeaf = GistPageIsLeaf(page);
		descend = !isLeaf && (maxlevel < 0 || cur.level < maxlevel);

		if (stat_out != NULL)
		{
			stat_out->numpages++;
			stat_out->tuplesize += used;
			stat_out->totalsize += BLCKSZ;
			if (stat_out->level < cur.level)
				stat_out->level = cur.level;
			if (isLeaf)
			{
				stat_out->numleafpages++;
				stat_out->leaftuplesize += used;
			}
		}

		if (descend && maxoff >= FirstOffsetNumber)
		{
			if (maxoff <= (OffsetNumber) lengthof(child_blks_buf))
			{
				child_blks = child_blks_buf;
				child_offs = tree_out ? child_offs_buf : NULL;
			}
			else
			{
				child_blks = (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);
				child_offs = tree_out ? (OffsetNumber *) palloc(sizeof(OffsetNumber) * maxoff) : NULL;
			}
		}

		for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
		{
			ItemId iid = PageGetItemId(page, i);

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			validTuples++;

			if (isLeaf)
			{
				if (stat_out != NULL)
				{
					stat_out->numtuple++;
					stat_out->numleaftuple++;
					if (ItemIdIsDead(iid))
						stat_out->numinvalidtuple++;
				}
			}
			else if (stat_out != NULL || descend)
			{
				IndexTuple which = (IndexTuple) PageGetItem(page, iid);

				if (stat_out != NULL)
				{
					stat_out->numtuple++;
					if (GistTupleIsInvalid(which))
						stat_out->numinvalidtuple++;
				}
				if (descend)
				{
					/* GistTupleIsInvalid only invalidates the union key, not childBlk */
					BlockNumber childBlk = ItemPointerGetBlockNumber(&(which->t_tid));

					if (BlockNumberIsValid(childBlk))
					{
						child_blks[nchildren] = childBlk;
						if (child_offs != NULL)
							child_offs[nchildren] = i;
						nchildren++;
					}
				}
			}
		}

		UnlockReleaseBuffer(buffer);

		if (tree_out != NULL)
		{
			appendStringInfoSpaces(tree_out, cur.level * 4);
			appendStringInfo(tree_out,
							 "%d(l:%d) blk: %u numTuple: %d free: %db(%.2f%%) rightlink:%u (%s)\n",
							 cur.coff, cur.level, cur.blk, validTuples, freeSpace,
							 100.0 * ((float) used) / ((float) GIST_USABLE_PAGESIZE),
							 rightlink,
							 (rightlink == InvalidBlockNumber) ? "InvalidBlockNumber" : "OK");
		}

		/* Push rightlink first, then children in reverse for left-to-right DFS */
		if (followRight)
			gevel_stack_push_unvisited(&stack, visited, index, &totalBlocks,
									   rightlink, cur.level, cur.coff, cur.parent_lsn);

		if (child_blks != NULL)
		{
			gevel_stack_push_children(&stack, visited, index, &totalBlocks,
									  child_blks, child_offs, nchildren,
									  cur.level + 1, page_lsn);
			if (child_blks != child_blks_buf)
			{
				pfree(child_blks);
				if (child_offs != NULL)
					pfree(child_offs);
			}
		}
	}

	gevel_stack_free(&stack);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
}

PG_FUNCTION_INFO_V1(gist_tree);
Datum
gist_tree(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = gevel_index_open(relOid, GIST_AM_OID);
	int				maxlevel = (PG_NARGS() > 1) ? PG_GETARG_INT32(1) : -1;
	StringInfoData	out;

	initStringInfo(&out);
	gevel_gist_walk(index, maxlevel, NULL, &out);
	gevel_index_close(index);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

static void
gevel_emit_gist_stat_record(ReturnSetInfo *rsinfo,
							Relation heapRel pg_attribute_unused(),
							Relation index, Oid idxOid)
{
	IdxStat info;

	gevel_gist_walk(index, -1, &info, NULL);
	gevel_put_idx_stat_record(rsinfo, idxOid, &info);
}

PG_FUNCTION_INFO_V1(gist_stat);
Datum
gist_stat(PG_FUNCTION_ARGS)
{
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index = gevel_index_open(relOid, GIST_AM_OID);
	IdxStat		info;

	gevel_gist_walk(index, -1, &info, NULL);
	gevel_index_close(index);

	PG_RETURN_TEXT_P(gevel_format_idx_stat(&info));
}

PG_FUNCTION_INFO_V1(gist_stat_record);
Datum
gist_stat_record(PG_FUNCTION_ARGS)
{
	return gevel_stat_record_common(fcinfo, GIST_AM_OID, false,
									gevel_emit_gist_stat_record);
}

/*
 * GiST inet_ops keys are GistInetKey (network_gist.c), not inet: varlena
 * header, family, minbits, commonbits, address.  A leaf becomes the indexed
 * value; an internal key becomes the smallest network containing its subtree
 * (address/min(minbits, commonbits)), or NULL if the subtree mixes families.
 */
static Datum
gevel_gist_inet_key_to_inet(Datum keydatum, bool isLeaf, bool *isnull)
{
	struct varlena *key = (struct varlena *) DatumGetPointer(keydatum);
	const unsigned char *data = (const unsigned char *) VARDATA_ANY(key);
	Size		len = VARSIZE_ANY_EXHDR(key);
	int			family;
	int			minbits;
	int			commonbits;
	int			maxbits;
	int			addrsize;
	inet	   *result;

	*isnull = true;
	if (len < 3)
		return (Datum) 0;

	family = data[0];
	minbits = data[1];
	commonbits = data[2];
	if (family == PGSQL_AF_INET)
	{
		maxbits = 32;
		addrsize = 4;
	}
	else if (family == PGSQL_AF_INET6)
	{
		maxbits = 128;
		addrsize = 16;
	}
	else
		return (Datum) 0;

	if (len < (Size) (3 + addrsize) || minbits > maxbits || commonbits > maxbits)
		return (Datum) 0;

	result = (inet *) palloc0(sizeof(inet));
	ip_family(result) = family;
	memcpy(ip_addr(result), data + 3, addrsize);
	if (isLeaf)
		ip_bits(result) = minbits;
	else
	{
		int			bits = Min(minbits, commonbits);
		int			i;

		/* clear host bits, so the value is also a valid cidr */
		for (i = 0; i < addrsize; i++)
		{
			if (i * 8 >= bits)
				ip_addr(result)[i] = 0;
			else if (i * 8 + 8 > bits)
				ip_addr(result)[i] &= (unsigned char) (0xFF << (8 - (bits - i * 8)));
		}
		ip_bits(result) = bits;
	}
	SET_INET_VARSIZE(result);

	*isnull = false;
	return InetPGetDatum(result);
}

PG_FUNCTION_INFO_V1(gist_print);
Datum
gist_print(PG_FUNCTION_ARGS)
{
	GevelTreePrintCtx ctx;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited;
	GevelBlockStack stack;
	bool	   *inet_cols;
	int			i;

	if (!gevel_tree_print_begin(fcinfo, GIST_AM_OID, &ctx))
		return (Datum) 0;

	inet_cols = (bool *) palloc0(sizeof(bool) * ctx.idx_natts);
	for (i = 0; i < IndexRelationGetNumberOfKeyAttributes(ctx.index); i++)
		inet_cols[i] = index_getprocid(ctx.index, i + 1, GIST_COMPRESS_PROC) == F_INET_GIST_COMPRESS;

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(ctx.totalBlocks, 1024));
	gevel_stack_init(&stack, 64);
	gevel_stack_push_unvisited(&stack, visited, ctx.index, &ctx.totalBlocks,
							   GIST_ROOT_BLKNO, 1, 0, InvalidXLogRecPtr);

	while (stack.len > 0)
	{
		GevelBlockStackElem cur = stack.elems[--stack.len];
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

		buffer = gevel_read_lock_buffer(ctx.index, cur.blk, strategy);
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
		followRight = gevel_gist_should_follow_right(cur.blk, p, cur.parent_lsn);
		rightlink = GistPageGetOpaque(p)->rightlink;
		key_natts = isLeaf
						? ctx.idx_natts
						: IndexRelationGetNumberOfKeyAttributes(ctx.index);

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

				if (BlockNumberIsValid(downlink))
					children[nchildren++] = downlink;
			}

			MemoryContextReset(ctx.tmpctx);
			oldcontext = MemoryContextSwitchTo(ctx.tmpctx);

			ctx.dvalues[0] = Int32GetDatum(cur.level);
			ctx.nulls[0] = false;
			ctx.dvalues[1] = BoolGetDatum(isValid);
			ctx.nulls[1] = false;

			gevel_extract_index_attrs(ctx.index, ctx.tupdesc, ituple, key_natts,
									  isInvalidKey, ctx.dvalues + 2, ctx.nulls + 2);

			for (i = 0; i < ctx.idx_natts; i++)
			{
				if (inet_cols[i] && !ctx.nulls[i + 2])
					ctx.dvalues[i + 2] = gevel_gist_inet_key_to_inet(ctx.dvalues[i + 2], isLeaf,
																	 &ctx.nulls[i + 2]);
			}

			if (ctx.include_tids)
			{
				int base = ctx.idx_natts + 2;

				ItemPointerSet(&tup_tid, cur.blk, off);
				target_tid = ituple->t_tid;

				ctx.dvalues[base] = PointerGetDatum(&tup_tid);
				ctx.nulls[base] = false;
				ctx.dvalues[base + 1] = PointerGetDatum(&target_tid);
				ctx.nulls[base + 1] = false;
			}

			MemoryContextSwitchTo(oldcontext);
			tuplestore_putvalues(ctx.tupstore, ctx.tupdesc, ctx.dvalues, ctx.nulls);
		}

		/* Push rightlink first, then children in reverse so DFS visits children left-to-right */
		if (followRight)
			gevel_stack_push_unvisited(&stack, visited, ctx.index, &ctx.totalBlocks,
									   rightlink, cur.level, 0, cur.parent_lsn);

		if (children != NULL)
		{
			gevel_stack_push_children(&stack, visited, ctx.index, &ctx.totalBlocks,
									  children, NULL, nchildren, cur.level + 1, page_lsn);
			if (children != children_buf)
				pfree(children);
		}
	}

	gevel_stack_free(&stack);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
	pfree(inet_cols);
	gevel_tree_print_end(&ctx);
	return (Datum) 0;
}

/* ================================================================
 * GIN inspection functions
 * ================================================================ */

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

/* Number of TIDs present in both sorted arrays */
static int
gevel_count_tid_matches(const ItemPointerData *a, int na,
						const ItemPointerData *b, int nb)
{
	int			i = 0;
	int			j = 0;
	int			n = 0;

	while (i < na && j < nb)
	{
		int			cmp = ItemPointerCompare((ItemPointer) &a[i], (ItemPointer) &b[j]);

		if (cmp <= 0)
			i++;
		if (cmp >= 0)
			j++;
		if (cmp == 0)
			n++;
	}
	return n;
}

/*
 * Count the heap TIDs of a posting tree; with probe (sorted heap TIDs), also
 * count in *nmatched how many of them are in the tree.
 */
static int32
gevel_gin_count_posting_tree(Relation index, BlockNumber rootblkno,
							 BlockNumber *totalBlocks,
							 BufferAccessStrategy strategy,
							 const ItemPointerData *probe, int nprobe,
							 int *nmatched)
{
	GinBtreeData		btree;
	GinBtreeStack	   *stack;
	uint64				totalRows = 0;
	gevel_visited_hash *visited = gevel_visited_init(16);
	Buffer				curbuf;
	bool				is_stack_buf = true;

#if PG_VERSION_NUM >= 170000
	stack = ginScanBeginPostingTree(&btree, index, rootblkno);
#else
	stack = ginScanBeginPostingTree(&btree, index, rootblkno, NULL);
#endif
	if (probe != NULL)
		*nmatched = 0;

	curbuf = stack->buffer;
	for (;;)
	{
		Page		dpage = BufferGetPage(curbuf);
		BlockNumber dblkno = BufferGetBlockNumber(curbuf);
		BlockNumber dnextblk = InvalidBlockNumber;
		bool		stop = false;

		CHECK_FOR_INTERRUPTS();
		if (gevel_visited_mark(visited, dblkno) || PageIsNew(dpage))
			stop = true;
		else
		{
			if (!GinPageIsDeleted(dpage) && GinPageIsLeaf(dpage))
			{
				if (probe != NULL)
				{
					ItemPointerData minItem;
					ItemPointer items;
					int			nitems;

					ItemPointerSetMin(&minItem);
					items = GinDataLeafPageGetItems(dpage, &nitems, minItem);
					totalRows += nitems;
					*nmatched += gevel_count_tid_matches(items, nitems, probe, nprobe);
					if (items != NULL)
						pfree(items);
				}
				else
					totalRows += ginDataLeafPageCountItems(dpage);
			}

			if (GinPageRightMost(dpage))
				stop = true;
			else
				dnextblk = GinPageGetOpaque(dpage)->rightlink;
		}

		LockBuffer(curbuf, GIN_UNLOCK);
		if (!is_stack_buf)
			ReleaseBuffer(curbuf);

		if (stop || dnextblk < GIN_ROOT_BLKNO ||
			!gevel_blkno_in_range(index, dnextblk, totalBlocks))
			break;

		curbuf = gevel_read_lock_buffer(index, dnextblk, strategy);
		is_stack_buf = false;
	}
	gevel_visited_free(visited);
	freeGinBtreeStack(stack);
	return (totalRows > PG_INT32_MAX) ? PG_INT32_MAX : (int32) totalRows;
}

/*
 * Descend internal GIN entry pages using binary search on target_attnum
 * and copy the first leaf page into pageCopy.
 */
static bool
gevel_gin_find_first_leaf(Relation index, GinState *ginstate,
						  OffsetNumber target_attnum, BlockNumber *totalBlocks,
						  BufferAccessStrategy strategy,
						  gevel_visited_hash *visited_entry,
						  PGAlignedBlock *pageCopy)
{
	BlockNumber blkno = GIN_ROOT_BLKNO;

	while (blkno >= GIN_ROOT_BLKNO &&
		   gevel_blkno_in_range(index, blkno, totalBlocks))
	{
		Buffer			buffer;
		Page			page;
		OffsetNumber	maxoff;
		OffsetNumber	chosen_off;
		bool			rightmost;
		BlockNumber		nextblk;

		CHECK_FOR_INTERRUPTS();

		if (gevel_visited_mark(visited_entry, blkno))
			return false;

		buffer = gevel_read_lock_buffer(index, blkno, strategy);
		page = BufferGetPage(buffer);

		if (PageIsNew(page))
		{
			UnlockReleaseBuffer(buffer);
			return false;
		}

		if (GinPageIsDeleted(page))
		{
			rightmost = GinPageRightMost(page);
			nextblk = GinPageGetOpaque(page)->rightlink;
			UnlockReleaseBuffer(buffer);
			if (rightmost)
				return false;
			blkno = nextblk;
			continue;
		}

		if (GinPageIsLeaf(page))
		{
			memcpy(pageCopy->data, page, BLCKSZ);
			UnlockReleaseBuffer(buffer);
			return true;
		}

		maxoff = PageGetMaxOffsetNumber(page);
		if (maxoff < FirstOffsetNumber)
		{
			UnlockReleaseBuffer(buffer);
			return false;
		}

		rightmost = GinPageRightMost(page);
		nextblk = GinPageGetOpaque(page)->rightlink;

		if (target_attnum == FirstOffsetNumber)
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

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					break;
				itup = (IndexTuple) PageGetItem(page, iid);

				if (gintuple_get_attrnum(ginstate, itup) >= target_attnum)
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
				return false;
			}
			itup = (IndexTuple) PageGetItem(page, iid);
			blkno = GinItemPointerGetBlockNumber(&itup->t_tid);
		}
		UnlockReleaseBuffer(buffer);
	}

	return false;
}

/*
 * gin_stat merges the fastupdate pending list into the entry-tree counts.
 * A (key, heap TID) can be in both at once, during a concurrent flush or
 * after a cancelled one, so pending TIDs already in the tree count once.
 * The list is read first, like GIN scans do, so concurrent flushes lose
 * nothing.
 */
typedef struct GevelGinPendingKey
{
	Datum			key;
	GinNullCategory category;
	ItemPointerData tid;		/* one heap TID while collecting */
	ItemPointerData *tids;		/* after grouping: sorted, distinct */
	int				ntids;
} GevelGinPendingKey;

typedef struct GevelGinCmpArg
{
	GinState	   *ginstate;
	OffsetNumber	attnum;
} GevelGinCmpArg;

static int
gevel_gin_pending_cmp(const void *a, const void *b, void *arg)
{
	const GevelGinPendingKey *ka = (const GevelGinPendingKey *) a;
	const GevelGinPendingKey *kb = (const GevelGinPendingKey *) b;
	GevelGinCmpArg *cmp = (GevelGinCmpArg *) arg;

	return ginCompareEntries(cmp->ginstate, cmp->attnum,
							 ka->key, ka->category, kb->key, kb->category);
}

/* Order by key, then heap TID */
static int
gevel_gin_pending_item_cmp(const void *a, const void *b, void *arg)
{
	int			res = gevel_gin_pending_cmp(a, b, arg);

	if (res != 0)
		return res;
	return ItemPointerCompare((ItemPointer) &((const GevelGinPendingKey *) a)->tid,
							  (ItemPointer) &((const GevelGinPendingKey *) b)->tid);
}

/*
 * Pending-list keys of column attnum in entry-tree order, each with its
 * sorted, distinct heap TIDs.
 */
static GevelGinPendingKey *
gevel_gin_collect_pending(Relation index, GinState *ginstate, OffsetNumber attnum,
						  BlockNumber *totalBlocks, BufferAccessStrategy strategy,
						  int *nkeys)
{
	Buffer		metabuf;
	Buffer		buf;
	BlockNumber blkno;
	gevel_visited_hash *visited;
	GevelGinPendingKey *keys;
	int			nitems = 0;
	int			cap = 64;
	ItemPointerData *alltids;
	int			nout;
	int			i;
	GevelGinCmpArg cmparg;

	*nkeys = 0;

	metabuf = gevel_read_lock_buffer(index, GIN_METAPAGE_BLKNO, strategy);
	blkno = GinPageGetMeta(BufferGetPage(metabuf))->head;
	if (blkno == InvalidBlockNumber ||
		!gevel_blkno_in_range(index, blkno, totalBlocks))
	{
		UnlockReleaseBuffer(metabuf);
		return NULL;
	}

	/* Lock the head before releasing the metapage, as scanPendingInsert does */
	buf = gevel_read_lock_buffer(index, blkno, strategy);
	UnlockReleaseBuffer(metabuf);

	keys = (GevelGinPendingKey *) palloc(sizeof(GevelGinPendingKey) * cap);
	visited = gevel_visited_init(16);
	gevel_visited_mark(visited, blkno);

	for (;;)
	{
		Page		page = BufferGetPage(buf);
		OffsetNumber maxoff;
		OffsetNumber off;
		BlockNumber next;
		Buffer		nextbuf;

		CHECK_FOR_INTERRUPTS();

		/* Stop if the list was flushed (and its pages deleted) concurrently */
		if (PageIsNew(page) || GinPageIsDeleted(page) || !GinPageIsList(page))
		{
			UnlockReleaseBuffer(buf);
			break;
		}

		maxoff = PageGetMaxOffsetNumber(page);
		for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
		{
			ItemId		iid = PageGetItemId(page, off);
			IndexTuple	itup;

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;
			itup = (IndexTuple) PageGetItem(page, iid);
			if (gintuple_get_attrnum(ginstate, itup) != attnum)
				continue;

			if (nitems == cap)
			{
				cap *= 2;
				keys = (GevelGinPendingKey *) repalloc(keys, sizeof(GevelGinPendingKey) * cap);
			}
			itup = CopyIndexTuple(itup);
			keys[nitems].key = gintuple_get_key(ginstate, itup, &keys[nitems].category);
			keys[nitems].tid = itup->t_tid;
			keys[nitems].tids = NULL;
			keys[nitems].ntids = 0;
			nitems++;
		}

		next = GinPageGetOpaque(page)->rightlink;
		if (next == InvalidBlockNumber ||
			!gevel_blkno_in_range(index, next, totalBlocks) ||
			gevel_visited_mark(visited, next))
		{
			UnlockReleaseBuffer(buf);
			break;
		}

		/* Lock coupling keeps a concurrent cleanup from deleting the next page */
		nextbuf = gevel_read_lock_buffer(index, next, strategy);
		UnlockReleaseBuffer(buf);
		buf = nextbuf;
	}
	gevel_visited_free(visited);

	if (nitems == 0)
	{
		pfree(keys);
		return NULL;
	}

	cmparg.ginstate = ginstate;
	cmparg.attnum = attnum;
	qsort_arg(keys, nitems, sizeof(GevelGinPendingKey), gevel_gin_pending_item_cmp, &cmparg);

	/* Collapse equal keys; each gets a slice of alltids */
	alltids = (ItemPointerData *) palloc(sizeof(ItemPointerData) * nitems);
	nout = -1;
	for (i = 0; i < nitems; i++)
	{
		ItemPointerData tid = keys[i].tid;

		if (nout < 0 || gevel_gin_pending_cmp(&keys[nout], &keys[i], &cmparg) != 0)
		{
			keys[++nout] = keys[i];
			keys[nout].tids = &alltids[i];
			keys[nout].ntids = 0;
		}
		else if (ItemPointerEquals(&keys[nout].tids[keys[nout].ntids - 1], &tid))
			continue;
		keys[nout].tids[keys[nout].ntids++] = tid;
	}
	*nkeys = nout + 1;
	return keys;
}

static void
gevel_gin_stat_put(Tuplestorestate *tupstore, TupleDesc tupdesc, MemoryContext tmpctx,
				   Form_pg_attribute att, Datum key, GinNullCategory category, int64 nrow)
{
	Datum		values[2];
	bool		nulls[2];

	MemoryContextReset(tmpctx);
	if (category != GIN_CAT_NORM_KEY)
	{
		values[0] = (Datum) 0;
		nulls[0] = true;
	}
	else
	{
		MemoryContext oldcontext = MemoryContextSwitchTo(tmpctx);

		values[0] = gevel_copy_datum(key, att->attbyval, att->attlen);
		MemoryContextSwitchTo(oldcontext);
		nulls[0] = false;
	}
	values[1] = Int32GetDatum((int32) Min(nrow, (int64) PG_INT32_MAX));
	nulls[1] = false;

	tuplestore_putvalues(tupstore, tupdesc, values, nulls);
}

PG_FUNCTION_INFO_V1(gin_stat);
Datum
gin_stat(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	int				attnum = (PG_NARGS() == 2) ? PG_GETARG_INT32(1) : 0;
	Relation		index = gevel_index_open(relOid, GIN_AM_OID);
	GinState		ginstate;
	Form_pg_attribute att;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BufferAccessStrategy strategy;
	BlockNumber		totalBlocks;
	gevel_visited_hash *visited_entry;
	MemoryContext	tmpctx;
	MemoryContext	pendctx;
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	bool			have_page;
	OffsetNumber	target_attnum;
	GevelGinPendingKey *pending;
	int				npending;
	int				pi = 0;
	GevelGinCmpArg	cmparg;

	if (attnum < 0 || attnum >= index->rd_att->natts)
	{
		char	   *relname = pstrdup(RelationGetRelationName(index));

		gevel_index_close(index);
		ereport(ERROR,
				(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				 errmsg("column number %d is out of range for index \"%s\"",
						attnum, relname)));
	}

	initGinState(&ginstate, index);
	att = INDEX_GET_ATTR(index, attnum);

	oldcontext = MemoryContextSwitchTo(rsinfo->econtext->ecxt_per_query_memory);
	tupdesc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(tupdesc, 1, "value",
					   att->atttypid, att->atttypmod, att->attndims);
	TupleDescInitEntry(tupdesc, 2, "nrow", INT4OID, -1, 0);
	MemoryContextSwitchTo(oldcontext);

	tupstore = gevel_init_materialized_srf(rsinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks <= GIN_ROOT_BLKNO)
	{
		gevel_index_close(index);
		return (Datum) 0;
	}

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited_entry = gevel_visited_init(64);
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "gin_stat_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	pendctx = AllocSetContextCreate(CurrentMemoryContext,
									"gin_stat_pending_list",
									ALLOCSET_DEFAULT_SIZES);
	target_attnum = (OffsetNumber) (attnum + 1);
	cmparg.ginstate = &ginstate;
	cmparg.attnum = target_attnum;

	oldcontext = MemoryContextSwitchTo(pendctx);
	pending = gevel_gin_collect_pending(index, &ginstate, target_attnum,
										&totalBlocks, strategy, &npending);
	MemoryContextSwitchTo(oldcontext);

	have_page = gevel_gin_find_first_leaf(index, &ginstate, target_attnum,
										  &totalBlocks, strategy,
										  visited_entry, &pageCopy);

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
				GinNullCategory category;
				Datum			key;
				int64			nrow;
				GevelGinPendingKey cur;
				const ItemPointerData *probe;
				int				nprobe;
				int				nmatched;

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

				key = gintuple_get_key(&ginstate, itup, &category);
				cur.key = key;
				cur.category = category;

				/* Pending-only keys that sort before this entry */
				while (pi < npending &&
					   gevel_gin_pending_cmp(&pending[pi], &cur, &cmparg) < 0)
				{
					gevel_gin_stat_put(tupstore, tupdesc, tmpctx, att,
									   pending[pi].key, pending[pi].category,
									   pending[pi].ntids);
					pi++;
				}

				probe = NULL;
				nprobe = 0;
				if (pi < npending &&
					gevel_gin_pending_cmp(&pending[pi], &cur, &cmparg) == 0)
				{
					probe = pending[pi].tids;
					nprobe = pending[pi].ntids;
					pi++;
				}
				nmatched = 0;

				if (GinIsPostingTree(itup))
					nrow = gevel_gin_count_posting_tree(index, GinGetPostingTree(itup),
														&totalBlocks, strategy,
														probe, nprobe, &nmatched);
				else if (probe != NULL)
				{
					int			nitems;
					ItemPointer items = ginReadTuple(&ginstate, target_attnum, itup, &nitems);

					nrow = nitems;
					nmatched = gevel_count_tid_matches(items, nitems, probe, nprobe);
					if (items != NULL)
						pfree(items);
				}
				else
					nrow = GinGetNPosting(itup);

				nrow += Max(nprobe - nmatched, 0);

				gevel_gin_stat_put(tupstore, tupdesc, tmpctx, att, key, category, nrow);
			}
		}

		have_page = false;
		if (done || rightmost || nextblk < GIN_ROOT_BLKNO ||
			!gevel_blkno_in_range(index, nextblk, &totalBlocks))
			break;
		if (gevel_visited_mark(visited_entry, nextblk))
			break;

		{
			Buffer	buffer = gevel_read_lock_buffer(index, nextblk, strategy);
			Page	page = BufferGetPage(buffer);

			if (!PageIsNew(page))
			{
				memcpy(pageCopy.data, page, BLCKSZ);
				have_page = true;
			}
			UnlockReleaseBuffer(buffer);
		}
	}

	for (; pi < npending; pi++)
		gevel_gin_stat_put(tupstore, tupdesc, tmpctx, att,
						   pending[pi].key, pending[pi].category, pending[pi].ntids);

	MemoryContextDelete(pendctx);
	MemoryContextDelete(tmpctx);
	gevel_visited_free(visited_entry);
	FreeAccessStrategy(strategy);
	gevel_index_close(index);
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

		buffer = gevel_read_lock_buffer(index, blkno, strategy);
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
				st->dataInnerFreeSpace += GinNonLeafDataPageGetFreeSpace(page);
				st->dataInnerTuplesCount += GinPageGetOpaque(page)->maxoff;
			}
		}
		else
		{
			OffsetNumber i,
						 maxoff = PageGetMaxOffsetNumber(page);
			bool		 is_leaf = GinPageIsLeaf(page);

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
				ItemId		iid = PageGetItemId(page, i);
				IndexTuple	itup;
				Size		dataOff;

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;

				itup = (IndexTuple) PageGetItem(page, iid);
				dataOff = IndexInfoFindDataOffset(itup->t_info);

				if (is_leaf)
				{
					st->entryLeafTuplesCount++;
					if (GinIsPostingTree(itup))
						st->entryAttrSize += IndexTupleSize(itup) - dataOff;
					else
					{
						int npost = GinGetNPosting(itup);

						if (npost > 0)
						{
							st->entryPostingCount += npost;
							if (GinItupIsCompressed(itup))
								st->entryPostingSize += SizeOfGinPostingList((GinPostingList *) GinGetPosting(itup));
							else
								st->entryPostingSize += npost * sizeof(ItemPointerData);
						}
						st->entryAttrSize += GinGetPostingOffset(itup) - dataOff;
					}
				}
				else
				{
					st->entryInnerTuplesCount++;
					st->entryAttrSize += IndexTupleSize(itup) - dataOff;
				}
			}
		}

		UnlockReleaseBuffer(buffer);
	}

	FreeAccessStrategy(strategy);
	st->totalPages = totalBlocks - 1;
}

PG_FUNCTION_INFO_V1(gin_statpage);
Datum
gin_statpage(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = gevel_index_open(relOid, GIN_AM_OID);
	GinPageStat		st;
	StringInfoData	out;

	gevel_compute_gin_statpage(index, &st);
	gevel_index_close(index);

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
			 st.entryAttrSize);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

static void
gevel_emit_gin_statpage_record(ReturnSetInfo *rsinfo,
							   Relation heapRel pg_attribute_unused(),
							   Relation index, Oid idxOid)
{
	GinPageStat st;
	Datum		values[22];
	bool		nulls[22];

	gevel_compute_gin_statpage(index, &st);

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

PG_FUNCTION_INFO_V1(gin_statpage_record);
Datum
gin_statpage_record(PG_FUNCTION_ARGS)
{
	return gevel_stat_record_common(fcinfo, GIN_AM_OID, false,
									gevel_emit_gin_statpage_record);
}

PG_FUNCTION_INFO_V1(gin_count_estimate);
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

		gevel_index_close(index);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("index \"%s\" is not valid", idxname)));
	}

	if (index->rd_opcintype[0] != TSVECTOROID)
	{
		char *idxname = pstrdup(RelationGetRelationName(index));

		gevel_index_close(index);
		table_close(heapRel, AccessShareLock);
		ereport(ERROR,
				(errcode(ERRCODE_WRONG_OBJECT_TYPE),
				 errmsg("first column of index \"%s\" is not of type tsvector",
						idxname)));
	}

	bitmap = tbm_create((Size) work_mem * 1024, NULL);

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

	index_endscan(scan);
	gevel_index_close(index);
	table_close(heapRel, AccessShareLock);

	PG_RETURN_INT64(count);
}

/* ================================================================
 * SP-GiST inspection functions
 * ================================================================ */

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

	if (totalBlocks <= SPGIST_ROOT_BLKNO)
		return;

	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = SPGIST_ROOT_BLKNO; blkno < totalBlocks; blkno++)
	{
		Buffer			buffer;
		Page			page;
		SpGistPageOpaque opaque;
		bool			isLeaf;
		OffsetNumber	i,
						max;
		int				pageFree;
		uint64			used;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_lock_buffer(index, blkno, strategy);
		page = BufferGetPage(buffer);

		if (PageIsNew(page) || SpGistPageIsDeleted(page))
		{
			st->deletedPages++;
			UnlockReleaseBuffer(buffer);
			continue;
		}

		isLeaf = SpGistPageIsLeaf(page);
		opaque = SpGistPageGetOpaque(page);
		max = PageGetMaxOffsetNumber(page);
		pageFree = PageGetExactFreeSpace(page);
		used = (bufferSize > pageFree) ? (uint64) (bufferSize - pageFree) : 0;

		st->usedSpace += used;
		if (pageFree == bufferSize)
			st->emptyPages++;

		if (isLeaf)
		{
			st->leafPages++;
			st->usedLeafSpace += used;
			st->nLeafPlaceholder += opaque->nPlaceholder;
			st->nLeafRedirect += opaque->nRedirection;
		}
		else
		{
			st->innerPages++;
			st->usedInnerSpace += used;
			st->nInnerPlaceholder += opaque->nPlaceholder;
			st->nInnerRedirect += opaque->nRedirection;
		}

		for (i = FirstOffsetNumber; i <= max; i = OffsetNumberNext(i))
		{
			ItemId			iid = PageGetItemId(page, i);
			SpGistDeadTuple dt;

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			dt = (SpGistDeadTuple) PageGetItem(page, iid);
			if (dt->tupstate != SPGIST_LIVE)
				continue;

			if (isLeaf)
				st->leafTuples++;
			else
			{
				st->innerTuples++;
				if (((SpGistInnerTuple) dt)->allTheSame)
					st->nAllTheSame++;
			}
		}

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
Datum
spgist_stat(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = gevel_index_open(relOid, SPGIST_AM_OID);
	SpGistPageStat	st;
	StringInfoData	out;

	gevel_compute_spgist_stat(index, &st);
	gevel_index_close(index);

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

static void
gevel_emit_spgist_stat_record(ReturnSetInfo *rsinfo,
							  Relation heapRel pg_attribute_unused(),
							  Relation index, Oid idxOid)
{
	SpGistPageStat	st;
	Datum			values[18];
	bool			nulls[18];

	gevel_compute_spgist_stat(index, &st);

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

PG_FUNCTION_INFO_V1(spgist_stat_record);
Datum
spgist_stat_record(PG_FUNCTION_ARGS)
{
	return gevel_stat_record_common(fcinfo, SPGIST_AM_OID, false,
									gevel_emit_spgist_stat_record);
}

typedef struct SpGistStackElem
{
	ItemPointerData iptr;
	int				level;
} SpGistStackElem;

typedef struct SpGistStack
{
	SpGistStackElem *elems;
	int				 len;
	int				 cap;
} SpGistStack;

static Oid
resolve_spgist_type(Relation index, SpGistTypeDesc *typedesc)
{
	if (typedesc->type != VOIDOID && OidIsValid(typedesc->type) &&
		get_typtype(typedesc->type) == TYPTYPE_PSEUDO)
	{
		Oid resolved = gevel_resolve_index_col_type(index, 0, typedesc->type, NULL);

		if (resolved != typedesc->type)
		{
			typedesc->type = resolved;
			get_typlenbyval(resolved, &typedesc->attlen, &typedesc->attbyval);
		}
	}
	return typedesc->type;
}

static inline void
spgist_stack_push(SpGistStack *s, Relation index,
				  BlockNumber *totalBlocks, ItemPointer ip, int level)
{
	BlockNumber blkno;

	if (!ItemPointerIsValid(ip))
		return;

	blkno = ItemPointerGetBlockNumber(ip);
	if (!gevel_blkno_in_range(index, blkno, totalBlocks))
		return;

	if (s->len == s->cap)
	{
		s->cap *= 2;
		s->elems = (SpGistStackElem *) repalloc(s->elems,
												sizeof(SpGistStackElem) * s->cap);
	}
	s->elems[s->len].iptr = *ip;
	s->elems[s->len].level = level;
	s->len++;
}

PG_FUNCTION_INFO_V1(spgist_print);
Datum
spgist_print(PG_FUNCTION_ARGS)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = gevel_index_open(relOid, SPGIST_AM_OID);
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
	gevel_sset_hash *visited;
	SpGistStack		stack;
	bool			chain_seen[MaxOffsetNumber + 1];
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
		Form_pg_attribute att = INDEX_GET_ATTR(index, k);

		TupleDescInitEntry(tupdesc, 8 + k, NameStr(att->attname),
						   att->atttypid, att->atttypmod, att->attndims);
	}
	MemoryContextSwitchTo(oldcontext);

	tupstore = gevel_init_materialized_srf(rsinfo, tupdesc);

	totalBlocks = RelationGetNumberOfBlocks(index);
	if (totalBlocks <= SPGIST_ROOT_BLKNO)
	{
		gevel_index_close(index);
		return (Datum) 0;
	}

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_sset_create(CurrentMemoryContext, 64, NULL);
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "spgist_print_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	stack.len = 0;
	stack.cap = 64;
	stack.elems = (SpGistStackElem *) palloc(sizeof(SpGistStackElem) * stack.cap);
	dvalues = (Datum *) palloc0(natts * sizeof(Datum));
	nulls = (bool *) palloc(natts * sizeof(bool));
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

	while (stack.len > 0)
	{
		SpGistStackElem cur = stack.elems[--stack.len];
		ItemPointerData cur_iptr = cur.iptr;
		int				level = cur.level;
		BlockNumber		blkno = ItemPointerGetBlockNumber(&cur_iptr);
		OffsetNumber	offset = ItemPointerGetOffsetNumber(&cur_iptr);
		Buffer			buffer;
		Page			page;
		Page			p;
		OffsetNumber	maxoff;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_lock_buffer(index, blkno, strategy);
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

			/* Leaf chains stay on one page: a per-page bitmap stops loops */
			memset(chain_seen, false, sizeof(bool) * (maxoff + 1));

			while (cur_off >= FirstOffsetNumber && cur_off <= maxoff &&
				   !chain_seen[cur_off])
			{
				ItemId			iid;
				OffsetNumber	next_off = InvalidOffsetNumber;

				chain_seen[cur_off] = true;

				iid = PageGetItemId(p, cur_off);
				if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
				{
					SpGistDeadTuple dt = (SpGistDeadTuple) PageGetItem(p, iid);

					if (dt->tupstate == SPGIST_REDIRECT)
					{
						if (!gevel_slot_mark(visited, blkno, cur_off, PageGetLSN(p)))
							spgist_stack_push(&stack, index, &totalBlocks, &dt->pointer, level);
					}
					else if (dt->tupstate == SPGIST_LIVE)
					{
						SpGistLeafTuple leafTuple = (SpGistLeafTuple) dt;
						ItemPointerData tup_tid;
						MemoryContext	tupctx;
						bool			storesNulls = SpGistPageStoresNulls(p);

						MemoryContextReset(tmpctx);
						tupctx = MemoryContextSwitchTo(tmpctx);

						memset(nulls, true, natts * sizeof(bool));
						ItemPointerSet(&tup_tid, blkno, cur_off);
						dvalues[0] = PointerGetDatum(&tup_tid);
						nulls[0] = false;
						dvalues[3] = Int32GetDatum(level);
						nulls[3] = false;

						if (idx_natts > 1)
						{
							spgDeformLeafTuple(leafTuple, state.leafTupDesc,
											   leafDatums, leafNulls,
											   storesNulls);
							if (!storesNulls && state.attLeafType.type != VOIDOID &&
								!leafNulls[0])
							{
								dvalues[7] = gevel_copy_datum(leafDatums[0],
															  state.attLeafType.attbyval,
															  state.attLeafType.attlen);
								nulls[7] = false;
							}

							for (k = 1; k < idx_natts; k++)
							{
								if (!leafNulls[k])
								{
									Form_pg_attribute att = INDEX_GET_ATTR(index, k);

									dvalues[7 + k] = gevel_copy_datum(leafDatums[k],
																	  att->attbyval,
																	  att->attlen);
									nulls[7 + k] = false;
								}
							}
						}
						else if (!storesNulls && state.attLeafType.type != VOIDOID)
						{
							dvalues[7] = gevel_copy_datum(SGLTDATUM(leafTuple, &state),
														  state.attLeafType.attbyval,
														  state.attLeafType.attlen);
							nulls[7] = false;
						}

						MemoryContextSwitchTo(tupctx);
						tuplestore_putvalues(tupstore, tupdesc, dvalues, nulls);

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

			if (gevel_slot_mark(visited, blkno, offset, PageGetLSN(p)))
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
			children = (innerTuple->nNodes > (int) lengthof(children_buf))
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

				memset(nulls, true, natts * sizeof(bool));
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
					dvalues[5] = gevel_copy_datum(SGITDATUM(innerTuple, &state),
												  state.attPrefixType.attbyval,
												  state.attPrefixType.attlen);
					nulls[5] = false;
				}

				if (!innerTuple->allTheSame &&
					OidIsValid(state.attLabelType.type) &&
					state.attLabelType.type != VOIDOID &&
					!IndexTupleHasNulls(node))
				{
					dvalues[6] = gevel_copy_datum(SGNTDATUM(node, &state),
												  state.attLabelType.attbyval,
												  state.attLabelType.attlen);
					nulls[6] = false;
				}

				MemoryContextSwitchTo(tupctx);
				tuplestore_putvalues(tupstore, tupdesc, dvalues, nulls);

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
	pfree(stack.elems);
	pfree(dvalues);
	pfree(nulls);
	MemoryContextDelete(tmpctx);
	gevel_sset_destroy(visited);
	FreeAccessStrategy(strategy);
	gevel_index_close(index);
	return (Datum) 0;
}

/* ================================================================
 * B-Tree inspection functions
 * ================================================================ */

static BlockNumber
gevel_btree_get_root_blkno(Relation index, BlockNumber *totalBlocks)
{
	Buffer		rootbuf;
	BlockNumber rootBlk = P_NONE;

	if (*totalBlocks == 0)
		return P_NONE;

	rootbuf = _bt_gettrueroot(index);
	if (BufferIsValid(rootbuf))
	{
		rootBlk = BufferGetBlockNumber(rootbuf);
		UnlockReleaseBuffer(rootbuf);
	}

	if (rootBlk == P_NONE || !gevel_blkno_in_range(index, rootBlk, totalBlocks))
		return P_NONE;

	return rootBlk;
}

/*
 * B-Tree walk shared by btree_stat(_record), btree_tree and btree_print.
 *
 * Pages are read depth-first from copies, so a page can split after its
 * parent was read, leaving the right half without a downlink in the copy.
 * Each child therefore carries its bound from the parent (the next pivot, or
 * the parent's high key for the last child; NULL means rightmost).  When the
 * child's high key no longer matches, it split, and the walk moves right like
 * a scan does (the invariant amcheck's bt_child_highkey_check checks).  It
 * also moves right through deleted and half-dead pages.
 */
typedef struct GevelBtStackElem
{
	BlockNumber blk;
	int			level;
	IndexTuple	bound;
} GevelBtStackElem;

/* The tuple behind iid, or NULL if unused or extending past the page */
static IndexTuple
gevel_bt_page_item(Page page, ItemId iid)
{
	IndexTuple	itup;

	if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid) ||
		ItemIdGetLength(iid) < sizeof(IndexTupleData) ||
		ItemIdGetOffset(iid) + ItemIdGetLength(iid) > BLCKSZ)
		return NULL;

	itup = (IndexTuple) PageGetItem(page, iid);
	if (IndexTupleSize(itup) < sizeof(IndexTupleData) ||
		IndexTupleSize(itup) > ItemIdGetLength(iid))
		return NULL;
	return itup;
}

typedef struct GevelBtStack
{
	GevelBtStackElem *elems;
	int			len;
	int			cap;
} GevelBtStack;

/* Called for every live page reached, with a private copy of the page */
typedef void (*GevelBtVisitFn) (void *arg, BlockNumber blk, int level, Page page);

/* Same comparison as amcheck's bt_pivot_tuple_identical() */
static bool
gevel_bt_pivot_identical(bool heapkeyspace, IndexTuple itup1, IndexTuple itup2)
{
	if (IndexTupleSize(itup1) != IndexTupleSize(itup2))
		return false;

	if (heapkeyspace)
	{
		/* the offset number holds the attribute count, so compare it too */
		return memcmp(&itup1->t_tid.ip_posid, &itup2->t_tid.ip_posid,
					  IndexTupleSize(itup1) - offsetof(ItemPointerData, ip_posid)) == 0;
	}

	/* Offset numbers are not reliable in pg_upgrade'd !heapkeyspace indexes */
	return memcmp(&itup1->t_info, &itup2->t_info,
				  IndexTupleSize(itup1) - offsetof(IndexTupleData, t_info)) == 0;
}

/*
 * Push blk unless it is out of range or already visited.  On success the
 * element takes ownership of bound; otherwise the caller still owns it.
 */
static bool
gevel_bt_stack_push(GevelBtStack *s, gevel_visited_hash *visited, Relation rel,
					BlockNumber *totalBlocks, BlockNumber blk, int level,
					IndexTuple bound)
{
	if (blk == P_NONE ||
		!gevel_blkno_in_range(rel, blk, totalBlocks) ||
		gevel_visited_mark(visited, blk))
		return false;

	if (s->len == s->cap)
	{
		s->cap *= 2;
		s->elems = (GevelBtStackElem *) repalloc(s->elems,
												 sizeof(GevelBtStackElem) * s->cap);
	}
	s->elems[s->len].blk = blk;
	s->elems[s->len].level = level;
	s->elems[s->len].bound = bound;
	s->len++;
	return true;
}

static bool
gevel_bt_must_move_right(Page page, BTPageOpaque opaque, IndexTuple bound,
						 bool heapkeyspace)
{
	IndexTuple	hikey;

	if (P_RIGHTMOST(opaque))
		return false;
	if (P_IGNORE(opaque) || bound == NULL || PageGetMaxOffsetNumber(page) < P_HIKEY)
		return true;

	hikey = gevel_bt_page_item(page, PageGetItemId(page, P_HIKEY));
	return hikey == NULL || !gevel_bt_pivot_identical(heapkeyspace, hikey, bound);
}

/* Push the children of internal page "page", leftmost on top */
static void
gevel_bt_push_children(GevelBtStack *s, gevel_visited_hash *visited, Relation index,
					   BlockNumber *totalBlocks, Page page, BTPageOpaque opaque,
					   int child_level)
{
	OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
	OffsetNumber off;
	BlockNumber *blks;
	IndexTuple *bounds;
	int			n = 0;
	int			k;

	if (maxoff < P_FIRSTDATAKEY(opaque))
		return;

	blks = (BlockNumber *) palloc(sizeof(BlockNumber) * maxoff);
	bounds = (IndexTuple *) palloc(sizeof(IndexTuple) * maxoff);

	for (off = P_FIRSTDATAKEY(opaque); off <= maxoff; off = OffsetNumberNext(off))
	{
		IndexTuple	itup = gevel_bt_page_item(page, PageGetItemId(page, off));

		if (itup == NULL)
			continue;
		/* This pivot bounds the previous child */
		if (n > 0)
			bounds[n - 1] = CopyIndexTuple(itup);
		blks[n] = BTreeTupleGetDownLink(itup);
		bounds[n] = NULL;
		n++;
	}

	/* The last child is bounded by this page's high key */
	if (n > 0 && !P_RIGHTMOST(opaque) && maxoff >= P_HIKEY)
	{
		IndexTuple	hikey = gevel_bt_page_item(page, PageGetItemId(page, P_HIKEY));

		if (hikey != NULL)
			bounds[n - 1] = CopyIndexTuple(hikey);
	}

	for (k = n - 1; k >= 0; k--)
	{
		if (!gevel_bt_stack_push(s, visited, index, totalBlocks, blks[k],
								 child_level, bounds[k]) && bounds[k] != NULL)
			pfree(bounds[k]);
	}

	pfree(blks);
	pfree(bounds);
}

/* Call visit for every live page; maxdepth -1 means no depth limit */
static void
gevel_btree_traverse(Relation index, int root_level, int maxdepth,
					 GevelBtVisitFn visit, void *arg)
{
	BlockNumber totalBlocks = RelationGetNumberOfBlocks(index);
	BlockNumber rootBlk;
	bool		heapkeyspace;
	bool		allequalimage;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited;
	GevelBtStack stack;
	PGAlignedBlock pageCopy;
	Page		p = (Page) pageCopy.data;

	rootBlk = gevel_btree_get_root_blkno(index, &totalBlocks);
	if (rootBlk == P_NONE)
		return;

	_bt_metaversion(index, &heapkeyspace, &allequalimage);
	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(totalBlocks, 1024));
	stack.len = 0;
	stack.cap = 64;
	stack.elems = (GevelBtStackElem *) palloc(sizeof(GevelBtStackElem) * stack.cap);

	gevel_bt_stack_push(&stack, visited, index, &totalBlocks, rootBlk, root_level, NULL);

	while (stack.len > 0)
	{
		GevelBtStackElem cur = stack.elems[--stack.len];
		Buffer		buffer;
		BTPageOpaque opaque;
		bool		ignore;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_bt_getbuf(index, cur.blk, strategy);
		memcpy(p, BufferGetPage(buffer), BLCKSZ);
		_bt_relbuf(index, buffer);

		opaque = (BTPageOpaque) PageGetSpecialPointer(p);
		ignore = P_IGNORE(opaque);

		if (!ignore)
			visit(arg, cur.blk, cur.level, p);

		/* Right sibling first, so it is visited after this page's subtree */
		if (gevel_bt_must_move_right(p, opaque, cur.bound, heapkeyspace) &&
			gevel_bt_stack_push(&stack, visited, index, &totalBlocks,
								opaque->btpo_next, cur.level, cur.bound))
			ereport(DEBUG1,
					(errmsg_internal("gevel: moving right from block %u to block %u of index \"%s\"",
									 cur.blk, opaque->btpo_next,
									 RelationGetRelationName(index))));
		else if (cur.bound != NULL)
			pfree(cur.bound);

		if (!ignore && !P_ISLEAF(opaque) &&
			(maxdepth < 0 || cur.level - root_level < maxdepth))
			gevel_bt_push_children(&stack, visited, index, &totalBlocks,
								   p, opaque, cur.level + 1);
	}

	pfree(stack.elems);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
}

typedef struct GevelBtWalkState
{
	IdxStat    *stat;
	StringInfo	tree;
} GevelBtWalkState;

static void
gevel_btree_walk_visit(void *arg, BlockNumber blk, int level, Page page)
{
	GevelBtWalkState *state = (GevelBtWalkState *) arg;
	IdxStat    *stat_out = state->stat;
	BTPageOpaque opaque = (BTPageOpaque) PageGetSpecialPointer(page);
	OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
	OffsetNumber i;
	bool		isLeaf = P_ISLEAF(opaque);
	int			numTuples = 0;

	if (stat_out != NULL)
	{
		int			exactFree = (int) PageGetExactFreeSpace(page);
		int			used = ((int) BTREE_USABLE_PAGESIZE > exactFree)
			? ((int) BTREE_USABLE_PAGESIZE - exactFree)
			: 0;

		stat_out->numpages++;
		stat_out->tuplesize += used;
		stat_out->totalsize += BLCKSZ;
		if (level > stat_out->level)
			stat_out->level = level;
		if (isLeaf)
		{
			stat_out->numleafpages++;
			stat_out->leaftuplesize += used;
		}
	}

	for (i = P_FIRSTDATAKEY(opaque); i <= maxoff; i = OffsetNumberNext(i))
	{
		ItemId		iid = PageGetItemId(page, i);

		if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
			continue;

		numTuples++;
		if (stat_out != NULL)
		{
			int			npost = 1;

			if (isLeaf)
			{
				IndexTuple	itup = (IndexTuple) PageGetItem(page, iid);

				if (BTreeTupleIsPosting(itup))
					npost = BTreeTupleGetNPosting(itup);
				stat_out->numleaftuple += npost;
			}
			stat_out->numtuple += npost;
			if (ItemIdIsDead(iid))
				stat_out->numinvalidtuple += npost;
		}
	}

	if (state->tree != NULL)
	{
		appendStringInfoSpaces(state->tree, level * 4);
		appendStringInfo(state->tree, "lvl: %d, blk: %u, numTuples: %d\n",
						 level, blk, numTuples);
	}
}

/*
 * Statistics collection (stat_out != NULL) and tree structure dump
 * (tree_out != NULL).  The root is level 0.
 */
static void
gevel_btree_walk(Relation index, int maxlevel, IdxStat *stat_out, StringInfo tree_out)
{
	GevelBtWalkState state;

	if (stat_out != NULL)
		memset(stat_out, 0, sizeof(IdxStat));

	state.stat = stat_out;
	state.tree = tree_out;
	gevel_btree_traverse(index, 0, maxlevel, gevel_btree_walk_visit, &state);
}

static void
gevel_emit_btree_stat_record(ReturnSetInfo *rsinfo,
							 Relation heapRel pg_attribute_unused(),
							 Relation index, Oid idxOid)
{
	IdxStat info;

	gevel_btree_walk(index, -1, &info, NULL);
	gevel_put_idx_stat_record(rsinfo, idxOid, &info);
}

PG_FUNCTION_INFO_V1(btree_stat);
Datum
btree_stat(PG_FUNCTION_ARGS)
{
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index = gevel_index_open(relOid, BTREE_AM_OID);
	IdxStat		info;

	gevel_btree_walk(index, -1, &info, NULL);
	gevel_index_close(index);

	PG_RETURN_TEXT_P(gevel_format_idx_stat(&info));
}

PG_FUNCTION_INFO_V1(btree_stat_record);
Datum
btree_stat_record(PG_FUNCTION_ARGS)
{
	return gevel_stat_record_common(fcinfo, BTREE_AM_OID, false,
									gevel_emit_btree_stat_record);
}

PG_FUNCTION_INFO_V1(btree_tree);
Datum
btree_tree(PG_FUNCTION_ARGS)
{
	Oid				relOid = gevel_resolve_index_oid(fcinfo);
	Relation		index = gevel_index_open(relOid, BTREE_AM_OID);
	int				maxlevel = (PG_NARGS() > 1) ? PG_GETARG_INT32(1) : -1;
	StringInfoData	out;

	initStringInfo(&out);
	gevel_btree_walk(index, maxlevel, NULL, &out);
	gevel_index_close(index);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

/* Emit one row per index tuple (one per heap TID for posting lists) */
static void
gevel_btree_print_visit(void *arg, BlockNumber blk, int level, Page p)
{
	GevelTreePrintCtx *ctx = (GevelTreePrintCtx *) arg;
	BTPageOpaque opaque = (BTPageOpaque) PageGetSpecialPointer(p);
	OffsetNumber maxoff = PageGetMaxOffsetNumber(p);
	OffsetNumber off;
	bool		isLeaf = P_ISLEAF(opaque);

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
			downlink = BTreeTupleGetDownLink(ituple);

		MemoryContextReset(ctx->tmpctx);
		oldcontext = MemoryContextSwitchTo(ctx->tmpctx);

		ctx->dvalues[0] = Int32GetDatum(level);
		ctx->nulls[0] = false;
		ctx->dvalues[1] = BoolGetDatum(!ItemIdIsDead(iid));
		ctx->nulls[1] = false;

		if (!isLeaf && off == P_FIRSTDATAKEY(opaque) && !BTreeTupleIsPivot(ituple))
			tup_natts = 0;
		else
			tup_natts = BTreeTupleGetNAtts(ituple, ctx->index);
		gevel_extract_index_attrs(ctx->index, ctx->tupdesc, ituple, tup_natts,
								  false, ctx->dvalues + 2, ctx->nulls + 2);
		MemoryContextSwitchTo(oldcontext);

		npost = (isLeaf && BTreeTupleIsPosting(ituple))
					? BTreeTupleGetNPosting(ituple)
					: 1;

		if (ctx->include_tids)
		{
			int				base = ctx->idx_natts + 2;
			ItemPointerData tup_tid;
			ItemPointerData target_tid;

			ItemPointerSet(&tup_tid, blk, off);
			ctx->dvalues[base] = PointerGetDatum(&tup_tid);
			ctx->nulls[base] = false;
			ctx->dvalues[base + 1] = PointerGetDatum(&target_tid);
			ctx->nulls[base + 1] = false;

			for (pidx = 0; pidx < npost; pidx++)
			{
				if (!isLeaf)
					ItemPointerSet(&target_tid, downlink, 0);
				else if (BTreeTupleIsPosting(ituple))
					target_tid = *BTreeTupleGetPostingN(ituple, pidx);
				else
					target_tid = ituple->t_tid;

				tuplestore_putvalues(ctx->tupstore, ctx->tupdesc, ctx->dvalues, ctx->nulls);
			}
		}
		else
		{
			for (pidx = 0; pidx < npost; pidx++)
				tuplestore_putvalues(ctx->tupstore, ctx->tupdesc, ctx->dvalues, ctx->nulls);
		}
	}
}

PG_FUNCTION_INFO_V1(btree_print);
Datum
btree_print(PG_FUNCTION_ARGS)
{
	GevelTreePrintCtx ctx;

	if (!gevel_tree_print_begin(fcinfo, BTREE_AM_OID, &ctx))
		return (Datum) 0;

	/* btree_print numbers the root as level 1 */
	gevel_btree_traverse(ctx.index, 1, -1, gevel_btree_print_visit, &ctx);

	gevel_tree_print_end(&ctx);
	return (Datum) 0;
}

/* ================================================================
 * BRIN inspection functions
 * ================================================================ */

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
	BlockNumber indexNumBlocks = RelationGetNumberOfBlocks(index);
	BlockNumber blkno;
	BlockNumber startBlk;
	BlockNumber heapNumBlocks;
	BlockNumber pagesPerRange;
	BrinRevmap *revmap;
	Buffer		buf;
	BufferAccessStrategy strategy;

	memset(st, 0, sizeof(BrinPageStat));

	if (indexNumBlocks == 0)
		return;

	revmap = GEVEL_BRIN_REVMAP_INIT(index, &pagesPerRange);
	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = 1; blkno < indexNumBlocks; blkno++)
	{
		Buffer	idxBuf;
		Page	idxPage;

		CHECK_FOR_INTERRUPTS();

		idxBuf = gevel_read_lock_buffer(index, blkno, strategy);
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

	heapNumBlocks = RelationGetNumberOfBlocks(heapRel);
	startBlk = 0;
	buf = InvalidBuffer;

	for (; startBlk < heapNumBlocks; )
	{
		BrinTuple  *tup;
		OffsetNumber off;
		Size		tupSize = 0;

		CHECK_FOR_INTERRUPTS();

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

PG_FUNCTION_INFO_V1(brin_stat);
Datum
brin_stat(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	Relation		index;
	Relation		heapRel;
	BrinPageStat	st;
	StringInfoData	out;

	gevel_open_heap_and_index(indexOid, BRIN_AM_OID, &heapRel, &index);
	gevel_compute_brin_stat(heapRel, index, &st);
	gevel_index_close(index);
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
		st.freeSpace);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

static void
gevel_emit_brin_stat_record(ReturnSetInfo *rsinfo, Relation heapRel,
							Relation index, Oid idxOid)
{
	BrinPageStat	st;
	Datum			values[7];
	bool			nulls[7];

	gevel_compute_brin_stat(heapRel, index, &st);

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

PG_FUNCTION_INFO_V1(brin_stat_record);
Datum
brin_stat_record(PG_FUNCTION_ARGS)
{
	return gevel_stat_record_common(fcinfo, BRIN_AM_OID, true,
									gevel_emit_brin_stat_record);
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
	if (numBlocks == 0 || RelationGetNumberOfBlocks(index) == 0)
	{
		gevel_index_close(index);
		table_close(heapRel, AccessShareLock);
		return;
	}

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
		BlockNumber		rangePages = Min(pagesPerRange, numBlocks - heapBlk);
		BlockNumber		endBlk = heapBlk + rangePages - 1;
		BrinTuple	   *tup;
		OffsetNumber	off = InvalidOffsetNumber;
		Size			tupSize = 0;
		bool			is_placeholder = false;
		bool			is_empty = false;
		BlockNumber		tup_blkno = InvalidBlockNumber;

		CHECK_FOR_INTERRUPTS();

		tup = GEVEL_BRIN_GET_TUPLE(revmap, heapBlk, &buf, &off, &tupSize,
								   BUFFER_LOCK_SHARE);

		if (tup)
		{
			is_placeholder = BrinTupleIsPlaceholder(tup);
			is_empty = BrinTupleIsEmptyRange(tup);
			tup_blkno = BufferGetBlockNumber(buf);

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
				format_brin_memtuple_values(&vals, bdesc, outfuncs, dtup);
		}

		if (rsinfo != NULL)
		{
			ItemPointerData tup_tid;
			Datum			values[8];
			bool			nulls[8];
			text		   *val_text = NULL;

			memset(nulls, true, sizeof(nulls));
			values[0] = Int64GetDatum((int64) heapBlk);
			nulls[0] = false;
			values[1] = Int64GetDatum((int64) endBlk);
			nulls[1] = false;
			values[2] = BoolGetDatum(tup != NULL);
			nulls[2] = false;

			if (tup)
			{
				ItemPointerSet(&tup_tid, tup_blkno, off);
				values[3] = PointerGetDatum(&tup_tid);
				nulls[3] = false;
				values[4] = Int32GetDatum((int32) tupSize);
				nulls[4] = false;
				values[5] = BoolGetDatum(is_placeholder);
				nulls[5] = false;
				values[6] = BoolGetDatum(is_empty);
				nulls[6] = false;

				if (!is_placeholder && !is_empty)
				{
					val_text = cstring_to_text_with_len(vals.data, vals.len);
					values[7] = PointerGetDatum(val_text);
					nulls[7] = false;
				}
			}

			tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
			if (val_text)
				pfree(val_text);
		}
		else if (tup)
		{
			appendStringInfo(text_out,
							 "Start block: %u; end block: %u; summarized: yes; tid: (%u,%u); size: %zu; placeholder: %s; empty: %s; values: %s\n",
							 heapBlk, endBlk, tup_blkno, off, tupSize,
							 is_placeholder ? "true" : "false",
							 is_empty ? "true" : "false",
							 vals.data);
		}
		else
		{
			appendStringInfo(text_out,
							 "Start block: %u; end block: %u; summarized: no\n",
							 heapBlk, endBlk);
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
	gevel_index_close(index);
	table_close(heapRel, AccessShareLock);
}

PG_FUNCTION_INFO_V1(brin_print);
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
Datum
brin_print_record(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);
	gevel_brin_print_internal(indexOid, rsinfo, NULL);
	return (Datum) 0;
}
