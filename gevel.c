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
#include "nodes/bitmapset.h"
#include "storage/bufmgr.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"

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

typedef struct {
	int				maxlevel;
	StringInfoData	out;
	BufferAccessStrategy strategy;
} IdxInfo;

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
		elog(ERROR, "\"%s\" is not an index", relname);
	}

	if (relam != expectedAmOid)
	{
		char *ns = get_namespace_name(RelationGetNamespace(rel));
		char *relname = pstrdup(RelationGetRelationName(rel));
		relation_close(rel, AccessShareLock);
		elog(ERROR, "Index %s.%s has wrong type", ns ? ns : "", relname);
	}

	if (relkind == RELKIND_INDEX)
	{
		if (keep_child_locks)
			LockRelationOid(rootOid, AccessShareLock);
		relation_close(rel, AccessShareLock);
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
gist_index_open(Oid relOid)
{
	return checkOpenedRelation(
				index_open(relOid, AccessShareLock), GIST_AM_OID);
}

#define	gist_index_close(r)	index_close((r), AccessShareLock)

static Relation
gin_index_open(Oid relOid)
{
	return checkOpenedRelation(
				index_open(relOid, AccessShareLock), GIN_AM_OID);
}

#define gin_index_close(r) index_close((r), AccessShareLock)

static Relation
btree_index_open(Oid relOid)
{
	return checkOpenedRelation(
				index_open(relOid, AccessShareLock), BTREE_AM_OID);
}

#define	btree_index_close(r)	index_close((r), AccessShareLock)

static Relation
brin_index_open(Oid indexOid)
{
	return checkOpenedRelation(
				index_open(indexOid, AccessShareLock), BRIN_AM_OID);
}

#define	brin_index_close(r)	index_close((r), AccessShareLock)

static Relation
spgist_index_open(Oid relOid)
{
	Relation index;

	gevel_require_superuser();
	index = relation_open(relOid, AccessShareLock);

	if (index->rd_rel->relkind == RELKIND_PARTITIONED_INDEX)
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
			 RelationGetRelationName(index));

	if (index->rd_rel->relkind != RELKIND_INDEX || index->rd_rel->relam != SPGIST_AM_OID)
		elog(ERROR, "relation \"%s\" is not an SPGiST index",
			 RelationGetRelationName(index));

	return index;
}

static Relation
checkOpenedRelation(Relation r, Oid PgAmOid) {
	gevel_require_superuser();

	if ( r->rd_index == NULL )
		elog(ERROR, "Relation %s.%s is not an index",
					get_namespace_name(RelationGetNamespace(r)),
					RelationGetRelationName(r)
			);

	if ( r->rd_rel->relkind == RELKIND_PARTITIONED_INDEX )
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
					RelationGetRelationName(r));

	if ( r->rd_rel->relam != PgAmOid )
		elog(ERROR, "Index %s.%s has wrong type",
					get_namespace_name(RelationGetNamespace(r)),
					RelationGetRelationName(r)
			);

	return r;
}

static void
gist_dumptree(Relation r, int level, BlockNumber blk, OffsetNumber coff, IdxInfo *info, Bitmapset **visited) {
	Buffer		buffer;
	Page		page;
	IndexTuple	which;
	ItemId		iid;
	OffsetNumber i,
				maxoff;
	int			exactFree;
	int			used;
	int			validTuples = 0;
	BlockNumber rightlink;
	BlockNumber totalBlocks;

	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (bms_is_member(blk, *visited))
		return;
	*visited = bms_add_member(*visited, blk);

	buffer = gevel_read_buffer(r, blk, info->strategy);
	LockBuffer(buffer, GIST_SHARE);
	page = (Page) BufferGetPage(buffer);

	if (PageIsNew(page) || GistPageIsDeleted(page))
	{
		UnlockReleaseBuffer(buffer);
		return;
	}

	maxoff = PageGetMaxOffsetNumber(page);
	for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
	{
		iid = PageGetItemId(page, i);
		if (ItemIdIsValid(iid) && ItemIdHasStorage(iid))
			validTuples++;
	}
	exactFree = (int) PageGetExactFreeSpace(page);
	used = ((int) GIST_USABLE_PAGESIZE > exactFree) ? ((int) GIST_USABLE_PAGESIZE - exactFree) : 0;
	rightlink = GistPageGetOpaque(page)->rightlink;
	totalBlocks = RelationGetNumberOfBlocks(r);

	appendStringInfoSpaces(&info->out, level * 4);
	appendStringInfo(&info->out, "%d(l:%d) blk: %u numTuple: %d free: %db(%.2f%%) rightlink:%u (%s)\n",
		coff,
		level,
		blk,
		validTuples,
		(int) PageGetFreeSpace(page),
		100.0 * ((float) used) / ((float) GIST_USABLE_PAGESIZE),
		rightlink,
		( rightlink == InvalidBlockNumber ) ? "InvalidBlockNumber" : "OK" );

	if (!GistPageIsLeaf(page) && ( info->maxlevel<0 || level<info->maxlevel ) )
	{
		BlockNumber *children = (BlockNumber *) palloc(sizeof(BlockNumber) * (maxoff + 1));
		int nchildren = 0;
		bool followRight = GistFollowRight(page);

		for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i)) {
			BlockNumber childBlk;

			iid = PageGetItemId(page, i);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;
			which = (IndexTuple) PageGetItem(page, iid);
			if (GistTupleIsInvalid(which))
				continue;
			childBlk = ItemPointerGetBlockNumber(&(which->t_tid));
			if (!BlockNumberIsValid(childBlk) || childBlk >= totalBlocks)
				continue;
			children[nchildren++] = childBlk;
		}
		UnlockReleaseBuffer(buffer);

		for (i = 0; i < nchildren; i++) {
			gist_dumptree(r, level + 1, children[i], i + FirstOffsetNumber, info, visited);
		}
		pfree(children);

		if (followRight && BlockNumberIsValid(rightlink) && rightlink < totalBlocks)
			gist_dumptree(r, level, rightlink, coff, info, visited);
	}
	else
	{
		bool followRight = GistFollowRight(page);
		UnlockReleaseBuffer(buffer);

		if (followRight && BlockNumberIsValid(rightlink) && rightlink < totalBlocks)
			gist_dumptree(r, level, rightlink, coff, info, visited);
	}
}

PG_FUNCTION_INFO_V1(gist_tree);
Datum	gist_tree(PG_FUNCTION_ARGS);
Datum
gist_tree(PG_FUNCTION_ARGS) {
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	IdxInfo		info;
	Bitmapset  *visited = NULL;
	text	   *res;

	index = gist_index_open(relOid);

	info.maxlevel = ( PG_NARGS() > 1 ) ? PG_GETARG_INT32(1) : -1;
	initStringInfo(&info.out);
	info.strategy = GetAccessStrategy(BAS_BULKREAD);

	if (RelationGetNumberOfBlocks(index) > 0)
		gist_dumptree(index, 0, GIST_ROOT_BLKNO, 0, &info, &visited);

	bms_free(visited);
	FreeAccessStrategy(info.strategy);
	gist_index_close(index);

	res = cstring_to_text_with_len(info.out.data, info.out.len);
	pfree(info.out.data);
	PG_RETURN_TEXT_P(res);
}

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

static void
gist_stattree(Relation r, int level, BlockNumber blk, OffsetNumber coff, IdxStat *info, Bitmapset **visited, BufferAccessStrategy strategy) {
	Buffer		buffer;
	Page		page;
	IndexTuple	which;
	ItemId		iid;
	OffsetNumber i,
				maxoff;
	int			used;
	int			freeSpace;
	BlockNumber rightlink;
	BlockNumber totalBlocks;
	bool		followRight;

	(void) coff;
	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (bms_is_member(blk, *visited))
		return;
	*visited = bms_add_member(*visited, blk);

	buffer = gevel_read_buffer(r, blk, strategy);
	LockBuffer(buffer, GIST_SHARE);
	page = (Page) BufferGetPage(buffer);

	if (PageIsNew(page) || GistPageIsDeleted(page))
	{
		UnlockReleaseBuffer(buffer);
		return;
	}

	maxoff = PageGetMaxOffsetNumber(page);
	freeSpace = (int) PageGetExactFreeSpace(page);
	used = ((int) GIST_USABLE_PAGESIZE > freeSpace) ? ((int) GIST_USABLE_PAGESIZE - freeSpace) : 0;
	rightlink = GistPageGetOpaque(page)->rightlink;
	totalBlocks = RelationGetNumberOfBlocks(r);
	followRight = GistFollowRight(page);

	info->numpages++;
	info->tuplesize += used;
	info->totalsize += BLCKSZ;
	if ( info->level < level )
		info->level = level;

	if (GistPageIsLeaf(page)) {
		info->numleafpages++;
		info->leaftuplesize += used;
		for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i)) {
			iid = PageGetItemId(page, i);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;
			info->numtuple++;
			info->numleaftuple++;
			if (ItemIdIsDead(iid))
				info->numinvalidtuple++;
		}
		UnlockReleaseBuffer(buffer);
	} else {
		BlockNumber *children = (BlockNumber *) palloc(sizeof(BlockNumber) * (maxoff + 1));
		int nchildren = 0;
		for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i)) {
			BlockNumber childBlk;

			iid = PageGetItemId(page, i);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;
			info->numtuple++;
			which = (IndexTuple) PageGetItem(page, iid);
			if ( GistTupleIsInvalid(which) )
			{
				info->numinvalidtuple++;
				continue;
			}
			childBlk = ItemPointerGetBlockNumber(&(which->t_tid));
			if (!BlockNumberIsValid(childBlk) || childBlk >= totalBlocks)
				continue;
			children[nchildren++] = childBlk;
		}
		UnlockReleaseBuffer(buffer);

		for (i = 0; i < nchildren; i++) {
			gist_stattree(r, level + 1, children[i], i + FirstOffsetNumber, info, visited, strategy);
		}
		pfree(children);
	}

	if (followRight && BlockNumberIsValid(rightlink) && rightlink < totalBlocks)
		gist_stattree(r, level, rightlink, 0, info, visited, strategy);
}

static void
gevel_compute_gist_stat(Relation index, IdxStat *info, bool *isEmpty)
{
	Bitmapset  *visited = NULL;

	memset(info, 0, sizeof(IdxStat));
	*isEmpty = (RelationGetNumberOfBlocks(index) == 0);

	if (!*isEmpty)
	{
		BufferAccessStrategy strategy = GetAccessStrategy(BAS_BULKREAD);
		gist_stattree(index, 0, GIST_ROOT_BLKNO, 0, info, &visited, strategy);
		bms_free(visited);
		FreeAccessStrategy(strategy);
	}
}

PG_FUNCTION_INFO_V1(gist_stat);
Datum	gist_stat(PG_FUNCTION_ARGS);
Datum
gist_stat(PG_FUNCTION_ARGS) {
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	IdxStat		info;
	StringInfoData out;
	text	   *res;
	bool		isEmpty;

	index = gist_index_open(relOid);
	gevel_compute_gist_stat(index, &info, &isEmpty);
	gist_index_close(index);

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
		isEmpty ? 0 : info.level+1,
		info.numpages,
		info.numleafpages,
		info.numtuple,
		info.numinvalidtuple,
		info.numleaftuple,
		info.tuplesize,
		info.leaftuplesize,
		info.totalsize);

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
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
		bool		isEmpty;
		Datum		values[10];
		bool		nulls[10];

		gevel_compute_gist_stat(index, &info, &isEmpty);
		gist_index_close(index);

		memset(nulls, false, sizeof(nulls));
		values[0] = ObjectIdGetDatum(idxOid);
		values[1] = Int32GetDatum(isEmpty ? 0 : info.level + 1);
		values[2] = Int64GetDatum((int64) info.numpages);
		values[3] = Int64GetDatum((int64) info.numleafpages);
		values[4] = Int64GetDatum((int64) info.numtuple);
		values[5] = Int64GetDatum((int64) info.numinvalidtuple);
		values[6] = Int64GetDatum((int64) info.numleaftuple);
		values[7] = Int64GetDatum((int64) info.tuplesize);
		values[8] = Int64GetDatum((int64) info.leaftuplesize);
		values[9] = Int64GetDatum((int64) info.totalsize);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	list_free(indexes);
	return (Datum) 0;
}

typedef struct GPItem {
	BlockNumber		blk;
	OffsetNumber	offset;
	int				level;
	struct GPItem	*next;
} GPItem;

typedef struct {
	Relation	index;
	Datum		*dvalues;
	bool		*nulls;
	GPItem		*item;
	Bitmapset	*visited;
	bool		include_tids;
	BufferAccessStrategy strategy;
	MemoryContext	tmpctx;
} TypeStorage;

static GPItem*
pushGPPage( FuncCallContext *funcctx, BlockNumber blk, int level ) {
	GPItem	*nitem;
	MemoryContext	 oldcontext;
	TypeStorage *st = (TypeStorage*)(funcctx->user_fctx);

	if (RelationGetNumberOfBlocks(st->index) <= blk)
		return st->item;

	if (bms_is_member(blk, st->visited))
		return st->item;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
	st->visited = bms_add_member(st->visited, blk);
	nitem = (GPItem*)palloc( sizeof(GPItem) );
	nitem->blk = blk;
	nitem->offset = FirstOffsetNumber;
	nitem->level = level;
	nitem->next = st->item;
	st->item = nitem;

	MemoryContextSwitchTo(oldcontext);
	return nitem;
}

static GPItem*
popGPPage( FuncCallContext *funcctx ) {
	TypeStorage *st = (TypeStorage*)(funcctx->user_fctx);
	GPItem  *oitem;

	if (st == NULL || st->item == NULL)
		return NULL;

	oitem = st->item;
	st->item = oitem->next;

	pfree( oitem );
	return st->item;
}

#define TS_GET_TYPEVAL(s, i, v)	TupleDescAttr((s)->index->rd_att, (i))->v

static void close_call( FuncCallContext  *funcctx );

static void
gist_print_cleanup_callback(void *arg) {
	FuncCallContext *funcctx = (FuncCallContext *) arg;
	close_call(funcctx);
}

static void
setup_firstcall(FuncCallContext *funcctx, Oid relOid, ReturnSetInfo *rsinfo) {
	MemoryContext	 oldcontext;
	TypeStorage	 *st;
	TupleDesc			tupdesc;
	char			attname[NAMEDATALEN];
	int				i;
	int				natts;
	bool			include_tids = false;
	MemoryContextCallback *cb;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

	st=(TypeStorage*)palloc( sizeof(TypeStorage) );
	memset(st,0,sizeof(TypeStorage));
	st->index = gist_index_open(relOid);
	st->tmpctx = AllocSetContextCreate(funcctx->multi_call_memory_ctx,
									   "gist_print_per_tuple",
									   ALLOCSET_DEFAULT_SIZES);
	st->strategy = GetAccessStrategy(BAS_BULKREAD);

	if (rsinfo && IsA(rsinfo, ReturnSetInfo) && rsinfo->expectedDesc != NULL &&
		rsinfo->expectedDesc->natts == st->index->rd_att->natts + 4)
		include_tids = true;

	st->include_tids = include_tids;
	natts = st->index->rd_att->natts + (include_tids ? 4 : 2);
	funcctx->user_fctx = (void*)st;

	tupdesc = CreateTemplateTupleDesc(natts);
	TupleDescInitEntry(tupdesc, 1, "level", INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, 2, "valid", BOOLOID, -1, 0);
	for (i = 0; i < st->index->rd_att->natts; i++) {
		sprintf(attname, "z%d", i+2);
		TupleDescInitEntry(
			tupdesc,
			i+3,
			attname,
			TS_GET_TYPEVAL(st, i, atttypid),
			TS_GET_TYPEVAL(st, i, atttypmod),
			TS_GET_TYPEVAL(st, i, attndims)
		);
	}
	if (include_tids)
	{
		TupleDescInitEntry(tupdesc, st->index->rd_att->natts + 3, "tid", TIDOID, -1, 0);
		TupleDescInitEntry(tupdesc, st->index->rd_att->natts + 4, "target_tid", TIDOID, -1, 0);
	}
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(tupdesc);
#endif
	BlessTupleDesc(tupdesc);

	st->dvalues = (Datum *) palloc(natts * sizeof(Datum));
	st->nulls = palloc(natts * sizeof(*st->nulls));

	funcctx->attinmeta = TupleDescGetAttInMetadata(tupdesc);

	cb = (MemoryContextCallback *) MemoryContextAlloc(funcctx->multi_call_memory_ctx, sizeof(MemoryContextCallback));
	cb->func = gist_print_cleanup_callback;
	cb->arg = (void *) funcctx;
	MemoryContextRegisterResetCallback(funcctx->multi_call_memory_ctx, cb);

	MemoryContextSwitchTo(oldcontext);

	if (RelationGetNumberOfBlocks(st->index) > 0)
		pushGPPage(funcctx, GIST_ROOT_BLKNO, 1);
	else
		st->item = NULL;
}

static void
close_call( FuncCallContext  *funcctx ) {
	TypeStorage *st = (TypeStorage*)(funcctx->user_fctx);

	if (st == NULL)
		return;

	if (!IsAbortedTransactionBlockState())
	{
		while(st->item && popGPPage(funcctx));

		if (st->visited)
		{
			bms_free(st->visited);
			st->visited = NULL;
		}
		if (st->strategy)
		{
			FreeAccessStrategy(st->strategy);
			st->strategy = NULL;
		}
		if (st->index) {
			gist_index_close(st->index);
			st->index = NULL;
		}
	}
	else
	{
		st->item = NULL;
		st->visited = NULL;
		st->strategy = NULL;
		st->index = NULL;
	}

	if (st->dvalues) {
		pfree(st->dvalues);
		st->dvalues = NULL;
	}
	if (st->nulls) {
		pfree(st->nulls);
		st->nulls = NULL;
	}

	funcctx->user_fctx = NULL;
}

PG_FUNCTION_INFO_V1(gist_print);
Datum	gist_print(PG_FUNCTION_ARGS);
Datum
gist_print(PG_FUNCTION_ARGS) {
	FuncCallContext  *funcctx;
	TypeStorage	 *st;
	Datum result=(Datum)0;
	ItemId		  iid;
	IndexTuple	  ituple;
	HeapTuple	   htuple;
	int i;
	int max_natts;
	bool isnull;
	MemoryContext oldcontext;

	if (SRF_IS_FIRSTCALL()) {
		Oid relOid = gevel_resolve_index_oid(fcinfo);
		funcctx = SRF_FIRSTCALL_INIT();
		setup_firstcall(funcctx, relOid, (ReturnSetInfo *) fcinfo->resultinfo);
	}

	funcctx = SRF_PERCALL_SETUP();
	st = (TypeStorage*)(funcctx->user_fctx);

	if ( !st || !st->item ) {
		close_call(funcctx);
		SRF_RETURN_DONE(funcctx);
	}

	CHECK_FOR_INTERRUPTS();

	/* Reset per-tuple memory context from previous iteration (Fix 2) */
	MemoryContextReset(st->tmpctx);

	while (st->item != NULL)
	{
		Buffer buffer;
		Page page;
		bool isLeaf;
		bool isInvalid;
		BlockNumber downlink = InvalidBlockNumber;
		BlockNumber rightlink = InvalidBlockNumber;
		bool followRight = false;
		int current_level;

		buffer = gevel_read_buffer(st->index, st->item->blk, st->strategy);
		LockBuffer(buffer, GIST_SHARE);
		page = (Page) BufferGetPage(buffer);

		if (PageIsNew(page) || GistPageIsDeleted(page) || st->item->offset > PageGetMaxOffsetNumber(page))
		{
			UnlockReleaseBuffer(buffer);
			popGPPage(funcctx);
			continue;
		}

		if (st->item->offset == FirstOffsetNumber && GistFollowRight(page))
		{
			followRight = true;
			rightlink = GistPageGetOpaque(page)->rightlink;
		}

		iid = PageGetItemId(page, st->item->offset);
		if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
		{
			current_level = st->item->level;
			st->item->offset = OffsetNumberNext(st->item->offset);
			UnlockReleaseBuffer(buffer);
			if (followRight && BlockNumberIsValid(rightlink))
				pushGPPage(funcctx, rightlink, current_level);
			continue;
		}

		ituple = (IndexTuple) PageGetItem(page, iid);
		isLeaf = GistPageIsLeaf(page);
		isInvalid = (!isLeaf && GistTupleIsInvalid(ituple)) || (isLeaf && ItemIdIsDead(iid));
		if (!isLeaf)
			downlink = ItemPointerGetBlockNumber(&(ituple->t_tid));
		current_level = st->item->level;

		max_natts = isLeaf
						? st->index->rd_att->natts
						: IndexRelationGetNumberOfKeyAttributes(st->index);

		/* Switch to per-tuple memory context for datum detoasting/copying */
		oldcontext = MemoryContextSwitchTo(st->tmpctx);

		st->dvalues[0] = Int32GetDatum(current_level);
		st->nulls[0] = false;
		st->dvalues[1] = BoolGetDatum(isInvalid ? false : true);
		st->nulls[1] = false;

		for (i = 2; i < st->index->rd_att->natts + 2; i++)
		{
			if (isInvalid || (i - 1 > max_natts))
			{
				st->dvalues[i] = (Datum) 0;
				st->nulls[i] = true;
			}
			else
			{
				Datum val = index_getattr(ituple, i - 1, st->index->rd_att, &isnull);
				if (isnull)
				{
					st->dvalues[i] = (Datum) 0;
					st->nulls[i] = true;
				}
				else
				{
					/* Fix 5: detoast & safe copy into tmpctx */
					Form_pg_attribute att = INDEX_GET_ATTR(st->index, i - 2);
					st->dvalues[i] = safe_index_datum(val, att);
					st->nulls[i] = false;
				}
			}
		}

		if (st->include_tids)
		{
			int			base = st->index->rd_att->natts + 2;
			ItemPointer tup_tid = (ItemPointer) palloc(sizeof(ItemPointerData));
			ItemPointer target_tid = (ItemPointer) palloc(sizeof(ItemPointerData));

			ItemPointerSet(tup_tid, st->item->blk, st->item->offset);
			*target_tid = ituple->t_tid;

			st->dvalues[base] = PointerGetDatum(tup_tid);
			st->nulls[base] = false;
			st->dvalues[base + 1] = PointerGetDatum(target_tid);
			st->nulls[base + 1] = false;
		}

		/* Advance offset for next inspection */
		st->item->offset = OffsetNumberNext(st->item->offset);

		/* Fix 3: Release buffer lock and pin BEFORE yielding control! */
		UnlockReleaseBuffer(buffer);

		/* Push rightlink for incomplete split at the same level, then child downlink */
		if (followRight && BlockNumberIsValid(rightlink))
			pushGPPage(funcctx, rightlink, current_level);
		if (!isLeaf && BlockNumberIsValid(downlink))
			pushGPPage(funcctx, downlink, current_level + 1);

		htuple = heap_form_tuple(funcctx->attinmeta->tupdesc, st->dvalues, st->nulls);
		result = HeapTupleGetDatum(htuple);

		MemoryContextSwitchTo(oldcontext);

		SRF_RETURN_NEXT(funcctx, result);
	}

	close_call(funcctx);
	SRF_RETURN_DONE(funcctx);
}

typedef struct GinStatState {
	Relation		index;
	GinState		ginstate;
	OffsetNumber	attnum;

	Buffer			buffer;
	bool			bufferIsLocked;
	OffsetNumber	offset;
	BlockNumber		last_blkno;
	XLogRecPtr		last_lsn;
	Datum			curval;
	GinNullCategory	category;
	Datum			dvalues[2];
	bool			nulls[2];
	BufferAccessStrategy strategy;
	MemoryContext	tmpctx;
} GinStatState;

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

static bool
moveRightIfItNeeded( GinStatState *st )
{
	Page page = BufferGetPage(st->buffer);

	while ( GinPageIsDeleted(page) || st->offset > PageGetMaxOffsetNumber(page) ) {
		/*
		* We scaned the whole page, so we should take right page
		*/
		BlockNumber blkno = GinPageGetOpaque(page)->rightlink;

		if ( GinPageRightMost(page) || !BlockNumberIsValid(blkno) )
			return false;  /* no more page */

		LockBuffer(st->buffer, GIN_UNLOCK);
		st->bufferIsLocked = false;
		ReleaseBuffer(st->buffer);
		st->buffer = gevel_read_buffer(st->index, blkno, st->strategy);
		LockBuffer(st->buffer, GIN_SHARE);
		st->bufferIsLocked = true;
		st->offset = FirstOffsetNumber;
		page = BufferGetPage(st->buffer);
	}

	return true;
}

/*
 * Refinds a previois position, at returns it has correctly
 * set offset and buffer is locked
 */
static bool
refindPosition(GinStatState *st)
{
	Page	page;

	/* find left if needed (it causes only for first search) */
	for (;;) {
		IndexTuple  itup;
		BlockNumber blkno;

		LockBuffer(st->buffer, GIN_SHARE);
		st->bufferIsLocked = true;

		page = BufferGetPage(st->buffer);
		if (GinPageIsLeaf(page))
			break;

		if (GinPageIsDeleted(page) || PageGetMaxOffsetNumber(page) < FirstOffsetNumber) {
			LockBuffer(st->buffer, GIN_UNLOCK);
			st->bufferIsLocked = false;
			return false;
		}

		itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, FirstOffsetNumber));
		blkno = GinItemPointerGetBlockNumber(&(itup)->t_tid);

		LockBuffer(st->buffer,GIN_UNLOCK);
		st->bufferIsLocked = false;
		ReleaseBuffer(st->buffer);
		st->buffer = gevel_read_buffer(st->index, blkno, st->strategy);
	}

	if (st->offset == InvalidOffsetNumber) {
		return true; /* gin_stat increments offset and moves right if needed */
	}

	/* Fast path: if page LSN is unchanged, the previous offset is still valid */
	if (!GinPageIsDeleted(page) &&
		RelationNeedsWAL(st->index) &&
		!XLogRecPtrIsInvalid(st->last_lsn) &&
		BufferGetBlockNumber(st->buffer) == st->last_blkno &&
		PageGetLSN(page) == st->last_lsn &&
		st->offset <= PageGetMaxOffsetNumber(page))
	{
		if (st->curval && !TS_GET_TYPEVAL(st, st->attnum, attbyval))
			pfree((void *) st->curval);
		st->curval = (Datum) 0;
		return true;
	}

	if (GinPageIsDeleted(page))
	{
		if (!moveRightIfItNeeded(st))
			return false;
	}

	for(;;) {
		int				cmp;
		GinNullCategory	category;
		Datum			datum;
		IndexTuple		itup;

		if (moveRightIfItNeeded(st)==false)
			return false;

		page = BufferGetPage(st->buffer);

		itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, st->offset));
		datum = gintuple_get_key(&st->ginstate, itup, &category);
		cmp = ginCompareAttEntries(&st->ginstate,
									st->attnum + 1, st->curval, st->category,
									gintuple_get_attrnum(&st->ginstate, itup), datum, category);
		if ( cmp <= 0 )
		{
			if ( st->curval && !TS_GET_TYPEVAL(st, st->attnum, attbyval) )
				pfree( (void*) st->curval );
			st->curval = (Datum)0;
			if ( cmp < 0 )
				st->offset--;
			return true;
		}

		st->offset++;
	}

	return false;
}

static void gin_close_call(FuncCallContext *funcctx);

static void
gin_stat_cleanup_callback(void *arg) {
	FuncCallContext *funcctx = (FuncCallContext *) arg;
	gin_close_call(funcctx);
}

static void
gin_setup_firstcall(FuncCallContext *funcctx, Oid relOid, int attnum) {
	MemoryContext	 oldcontext;
	GinStatState	 *st;
	TupleDesc			tupdesc;
	MemoryContextCallback *cb;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

	st=(GinStatState*)palloc( sizeof(GinStatState) );
	memset(st,0,sizeof(GinStatState));
	st->index = gin_index_open(relOid);
	initGinState( &st->ginstate, st->index );
	st->tmpctx = AllocSetContextCreate(funcctx->multi_call_memory_ctx,
									   "gin_stat_per_tuple",
									   ALLOCSET_DEFAULT_SIZES);
	st->strategy = GetAccessStrategy(BAS_BULKREAD);
	st->last_blkno = InvalidBlockNumber;
	st->last_lsn = InvalidXLogRecPtr;

	if (attnum < 0 || attnum >= st->index->rd_att->natts)
		elog(ERROR,"Wrong column's number");
	st->attnum = attnum;

	funcctx->user_fctx = (void*)st;

	tupdesc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(tupdesc, 1, "value",
			TS_GET_TYPEVAL(st, st->attnum, atttypid),
			TS_GET_TYPEVAL(st, st->attnum, atttypmod),
			TS_GET_TYPEVAL(st, st->attnum, attndims));
	TupleDescInitEntry(tupdesc, 2, "nrow", INT4OID, -1, 0);
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(tupdesc);
#endif
	BlessTupleDesc(tupdesc);

	memset( st->nulls, false, 2*sizeof(*st->nulls) );

	funcctx->attinmeta = TupleDescGetAttInMetadata(tupdesc);

	cb = (MemoryContextCallback *) MemoryContextAlloc(funcctx->multi_call_memory_ctx, sizeof(MemoryContextCallback));
	cb->func = gin_stat_cleanup_callback;
	cb->arg = (void *) funcctx;
	MemoryContextRegisterResetCallback(funcctx->multi_call_memory_ctx, cb);

	MemoryContextSwitchTo(oldcontext);

	st->offset = InvalidOffsetNumber;
	if (RelationGetNumberOfBlocks(st->index) <= GIN_ROOT_BLKNO)
		st->buffer = InvalidBuffer;
	else
		st->buffer = gevel_read_buffer(st->index, GIN_ROOT_BLKNO, st->strategy);
	st->bufferIsLocked = false;
}

static void
gin_close_call(FuncCallContext *funcctx) {
	GinStatState *st = (GinStatState*)(funcctx->user_fctx);

	if (st == NULL)
		return;

	if (!IsAbortedTransactionBlockState())
	{
		if (BufferIsValid(st->buffer)) {
			if (st->bufferIsLocked)
				UnlockReleaseBuffer(st->buffer);
			else
				ReleaseBuffer(st->buffer);
			st->buffer = InvalidBuffer;
			st->bufferIsLocked = false;
		}
		if (st->strategy)
		{
			FreeAccessStrategy(st->strategy);
			st->strategy = NULL;
		}
		if (st->index) {
			gin_index_close(st->index);
			st->index = NULL;
		}
	}
	else
	{
		st->buffer = InvalidBuffer;
		st->bufferIsLocked = false;
		st->strategy = NULL;
		st->index = NULL;
	}

	if (st->curval && !TS_GET_TYPEVAL(st, st->attnum, attbyval))
	{
		pfree((void*) st->curval);
		st->curval = (Datum)0;
	}

	funcctx->user_fctx = NULL;
}

static void
processTuple( FuncCallContext  *funcctx,  GinStatState *st, IndexTuple itup ) {
	MemoryContext		oldcontext;
	Datum				key;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

	key = gintuple_get_key(&st->ginstate, itup, &st->category);

	if (st->category != GIN_CAT_NORM_KEY)
		st->curval = (Datum)0;
	else
	st->curval = datumCopy(
					key,
					TS_GET_TYPEVAL(st, st->attnum, attbyval),
					TS_GET_TYPEVAL(st, st->attnum, attlen));
	MemoryContextSwitchTo(oldcontext);

	st->dvalues[0] = st->curval;
	/* do no distiguish various null category */
	st->nulls[0] = (st->category == GIN_CAT_NORM_KEY) ? false : true;

	st->last_blkno = BufferGetBlockNumber(st->buffer);
	st->last_lsn = PageGetLSN(BufferGetPage(st->buffer));

	if ( GinIsPostingTree(itup) ) {
		BlockNumber	rootblkno = GinGetPostingTree(itup);
		GinBtreeData	btree;
		GinBtreeStack	*stack;
		uint64		totalRows = 0;
		Bitmapset  *visited_data = NULL;
		Buffer		curbuf;
		bool		is_stack_buf = true;

		LockBuffer(st->buffer, GIN_UNLOCK);
		st->bufferIsLocked = false;
#if PG_VERSION_NUM >= 170000
		stack = ginScanBeginPostingTree(&btree, st->index, rootblkno);
#else
		stack = ginScanBeginPostingTree(&btree, st->index, rootblkno, NULL);
#endif
		curbuf = stack->buffer;
		for (;;)
		{
			Page		dpage = BufferGetPage(curbuf);
			BlockNumber dblkno = BufferGetBlockNumber(curbuf);
			BlockNumber nextblk;
			bool		rightmost;

			CHECK_FOR_INTERRUPTS();
			if (bms_is_member(dblkno, visited_data))
			{
				LockBuffer(curbuf, GIN_UNLOCK);
				if (!is_stack_buf)
					ReleaseBuffer(curbuf);
				break;
			}
			visited_data = bms_add_member(visited_data, dblkno);

			if (!PageIsNew(dpage) && !GinPageIsDeleted(dpage) && GinPageIsLeaf(dpage))
				totalRows += ginDataLeafPageCountItems(dpage);

			rightmost = GinPageRightMost(dpage);
			nextblk = GinPageGetOpaque(dpage)->rightlink;
			LockBuffer(curbuf, GIN_UNLOCK);
			if (!is_stack_buf)
				ReleaseBuffer(curbuf);

			if (rightmost || !BlockNumberIsValid(nextblk))
				break;

			curbuf = gevel_read_buffer(st->index, nextblk, st->strategy);
			LockBuffer(curbuf, GIN_SHARE);
			is_stack_buf = false;
		}
		bms_free(visited_data);
		st->dvalues[1] = Int32GetDatum( (totalRows > PG_INT32_MAX) ? PG_INT32_MAX : (int32) totalRows );
		freeGinBtreeStack(stack);
	} else {
		st->dvalues[1] = Int32GetDatum( GinGetNPosting(itup) );
		LockBuffer(st->buffer, GIN_UNLOCK);
		st->bufferIsLocked = false;
	}
}

PG_FUNCTION_INFO_V1(gin_stat);
Datum	gin_stat(PG_FUNCTION_ARGS);
Datum
gin_stat(PG_FUNCTION_ARGS) {
	FuncCallContext  *funcctx;
	GinStatState	 *st;
	Datum result=(Datum)0;
	IndexTuple	  ituple;
	HeapTuple	   htuple;
	Page page;

	if (SRF_IS_FIRSTCALL()) {
		Oid relOid = gevel_resolve_index_oid(fcinfo);
		funcctx = SRF_FIRSTCALL_INIT();
		gin_setup_firstcall(funcctx, relOid, (PG_NARGS()==2) ? PG_GETARG_INT32(1) : 0 );
	}

	funcctx = SRF_PERCALL_SETUP();
	st = (GinStatState*)(funcctx->user_fctx);

	if ( !st || !BufferIsValid(st->buffer) || refindPosition(st) == false ) {
		gin_close_call(funcctx);
		SRF_RETURN_DONE(funcctx);
	}

	/* Reset per-tuple memory context from previous iteration (Fix 2) */
	MemoryContextReset(st->tmpctx);

	for(;;) {
		CHECK_FOR_INTERRUPTS();

		st->offset++;

		if (moveRightIfItNeeded(st)==false) {
			gin_close_call(funcctx);
			SRF_RETURN_DONE(funcctx);
		}

		page = BufferGetPage(st->buffer);
		ituple = (IndexTuple) PageGetItem(page, PageGetItemId(page, st->offset));

		if (st->attnum + 1 == gintuple_get_attrnum(&st->ginstate, ituple))
			break;
		if (gintuple_get_attrnum(&st->ginstate, ituple) > st->attnum + 1) {
			gin_close_call(funcctx);
			SRF_RETURN_DONE(funcctx);
		}
	}

	processTuple( funcctx,  st, ituple );

	{
		MemoryContext oldcontext = MemoryContextSwitchTo(st->tmpctx);
		htuple = heap_form_tuple(funcctx->attinmeta->tupdesc, st->dvalues, st->nulls);
		result = HeapTupleGetDatum(htuple);
		MemoryContextSwitchTo(oldcontext);
	}

	SRF_RETURN_NEXT(funcctx, result);
}

PG_FUNCTION_INFO_V1(gin_count_estimate);
Datum gin_count_estimate(PG_FUNCTION_ARGS);
Datum
gin_count_estimate(PG_FUNCTION_ARGS) {
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	Relation		index;
	Relation		heapRel;
	IndexScanDesc	scan;
	int64			count = 0;
	int64			exact_tuples = 0;
	int64			lossy_pages = 0;
	ScanKeyData		key;
	Oid				heapOid;
	TIDBitmap		*bitmap;

	if (get_rel_relkind(indexOid) == RELKIND_PARTITIONED_INDEX)
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
			 get_rel_name(indexOid));

	heapOid = IndexGetRelation(indexOid, true);
	if (!OidIsValid(heapOid))
	{
		char *relname = get_rel_name(indexOid);
		elog(ERROR, "\"%s\" is not an index", relname ? relname : "unknown");
	}

	/* Strict lock hierarchy: table first, then index */
	heapRel = table_open(heapOid, AccessShareLock);
	index = gin_index_open(indexOid);

	if (!index->rd_index->indisvalid) {
		char *idxname = pstrdup(RelationGetRelationName(index));
		gin_index_close(index);
		table_close(heapRel, AccessShareLock);
		elog(ERROR, "index \"%s\" is not valid", idxname);
	}

	if ( index->rd_opcintype[0] != TSVECTOROID ) {
		gin_index_close(index);
		table_close(heapRel, AccessShareLock);
		elog(ERROR, "Column type is not a tsvector");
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
			int	i,
				max;

			st->innerPages++;
			max = PageGetMaxOffsetNumber(page);
			st->nInnerPlaceholder += SpGistPageGetOpaque(page)->nPlaceholder;
			st->nInnerRedirect += SpGistPageGetOpaque(page)->nRedirection;
			for (i = FirstOffsetNumber; i <= max; i++)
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

		if (bufferSize < 0)
			bufferSize = BufferGetPageSize(buffer)
				- MAXALIGN(sizeof(SpGistPageOpaqueData))
				- SizeOfPageHeaderData;

		pageFree = PageGetExactFreeSpace(page);

		st->usedSpace += (uint64) (bufferSize - pageFree);
		if (SpGistPageIsLeaf(page))
			st->usedLeafSpace += (uint64) (bufferSize - pageFree);
		else
			st->usedInnerSpace += (uint64) (bufferSize - pageFree);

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
	text		   *res;

	gevel_compute_spgist_stat(index, &st);
	index_close(index, AccessShareLock);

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

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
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
		index_close(index, AccessShareLock);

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

typedef struct SPGistPrintStackElem {
	ItemPointerData		iptr;
	int16				nlabel;
	int					level;
} SPGistPrintStackElem;

typedef struct SPGistPrint {
	SpGistState	state;
	Relation	index;
	Datum	   *dvalues;
	bool	   *nulls;
	int			natts;
	Datum	   *leafDatums;
	bool	   *leafNulls;
	List	   *stack;
	Bitmapset  *visited;
	BufferAccessStrategy strategy;
	MemoryContext	tmpctx;
} SPGistPrint;

static Oid
resolve_spgist_type(Relation index, SpGistTypeDesc *typedesc)
{
	if (typedesc->type != VOIDOID && get_typtype(typedesc->type) == TYPTYPE_PSEUDO)
	{
		Oid concreteType = INDEX_GET_ATTR(index, 0)->atttypid;

		if (typedesc->type == ANYELEMENTOID || typedesc->type == ANYNONARRAYOID)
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

static void
pushSPGistPrint(FuncCallContext *funcctx, SPGistPrint *prst, ItemPointer ip, int level) {
	BlockNumber				blkno = ItemPointerGetBlockNumber(ip);
	MemoryContext			oldcontext;
	SPGistPrintStackElem	*e;

	if (!BlockNumberIsValid(blkno) || blkno >= RelationGetNumberOfBlocks(prst->index))
		return;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

	e = palloc(sizeof(*e));
	e->iptr = *ip;
	e->nlabel = 0;
	e->level = level;
	prst->stack = lcons(e, prst->stack);

	MemoryContextSwitchTo(oldcontext);
}

static void
spgist_push_next_root_leaf(FuncCallContext *funcctx, SPGistPrint *prst,
						   Page page, BlockNumber blkno,
						   OffsetNumber offset, int level)
{
	if (SpGistBlockIsRoot(blkno) && SpGistPageIsLeaf(page) &&
		offset < PageGetMaxOffsetNumber(page))
	{
		ItemPointerData next_ipd;

		ItemPointerSet(&next_ipd, blkno, offset + 1);
		pushSPGistPrint(funcctx, prst, &next_ipd, level);
	}
}

static void
spgist_print_cleanup_callback(void *arg)
{
	SPGistPrint *prst = (SPGistPrint *) arg;
	if (prst && prst->index != NULL)
	{
		if (!IsAbortedTransactionBlockState())
			index_close(prst->index, AccessShareLock);
		prst->index = NULL;
	}
}

static void
close_spgist_print(SPGistPrint *prst) {
	if (prst && prst->index != NULL)
	{
		if (!IsAbortedTransactionBlockState())
		{
			if (prst->visited)
			{
				bms_free(prst->visited);
				prst->visited = NULL;
			}
			if (prst->strategy)
			{
				FreeAccessStrategy(prst->strategy);
				prst->strategy = NULL;
			}
			index_close(prst->index, AccessShareLock);
		}
		else
		{
			prst->visited = NULL;
			prst->strategy = NULL;
		}
		prst->index = NULL;
	}
}

PG_FUNCTION_INFO_V1(spgist_print);
Datum spgist_print(PG_FUNCTION_ARGS);
Datum
spgist_print(PG_FUNCTION_ARGS)
{
	FuncCallContext			*funcctx;
	SPGistPrint				*prst;
	SPGistPrintStackElem	*s;
	HeapTuple				htuple;
	Datum					result;
	MemoryContext			oldcontext;

	if (SRF_IS_FIRSTCALL()) {
		Oid				relOid = gevel_resolve_index_oid(fcinfo);
		Relation		index = spgist_index_open(relOid);
		ItemPointerData	ipd;
		TupleDesc		tupdesc;
		MemoryContextCallback *cb;

		funcctx = SRF_FIRSTCALL_INIT();

		oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

		prst = palloc0(sizeof(*prst));

		prst->index = index;
		initSpGistState(&prst->state, index);
		prst->strategy = GetAccessStrategy(BAS_BULKREAD);
		prst->tmpctx = AllocSetContextCreate(funcctx->multi_call_memory_ctx,
											 "spgist_print_per_tuple",
											 ALLOCSET_DEFAULT_SIZES);

		{
			Oid prefixType = resolve_spgist_type(index, &prst->state.attPrefixType);
			Oid labelType = resolve_spgist_type(index, &prst->state.attLabelType);
			Oid leafType = resolve_spgist_type(index, &prst->state.attLeafType);
			int idx_natts = index->rd_att->natts;
			int k;

			prst->natts = 8 + (idx_natts > 1 ? idx_natts - 1 : 0);
			prst->dvalues = (Datum *) palloc0(prst->natts * sizeof(Datum));
			prst->nulls = (bool *) palloc0(prst->natts * sizeof(bool));
			if (idx_natts > 1)
			{
				prst->leafDatums = (Datum *) palloc(idx_natts * sizeof(Datum));
				prst->leafNulls = (bool *) palloc(idx_natts * sizeof(bool));
			}

			tupdesc = CreateTemplateTupleDesc(prst->natts);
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
		}

#if PG_VERSION_NUM >= 190000
		TupleDescFinalize(tupdesc);
#endif
		BlessTupleDesc(tupdesc);

		funcctx->attinmeta = TupleDescGetAttInMetadata(tupdesc);

		funcctx->user_fctx = (void*)prst;

		cb = (MemoryContextCallback *) palloc(sizeof(MemoryContextCallback));
		cb->func = spgist_print_cleanup_callback;
		cb->arg = (void *) prst;
		MemoryContextRegisterResetCallback(funcctx->multi_call_memory_ctx, cb);

		prst->stack = NIL;
		if (RelationGetNumberOfBlocks(index) > SPGIST_ROOT_BLKNO)
		{
			ItemPointerSet(&ipd, SPGIST_ROOT_BLKNO, FirstOffsetNumber);
			pushSPGistPrint(funcctx, prst, &ipd, 1);
			if (RelationGetNumberOfBlocks(index) > SPGIST_NULL_BLKNO)
			{
				ItemPointerSet(&ipd, SPGIST_NULL_BLKNO, FirstOffsetNumber);
				pushSPGistPrint(funcctx, prst, &ipd, 1);
			}
		}

		MemoryContextSwitchTo(oldcontext);
	}

	funcctx = SRF_PERCALL_SETUP();
	prst = (SPGistPrint*)(funcctx->user_fctx);

	/* Reset per-tuple memory context from previous call (Fix 2) */
	MemoryContextReset(prst->tmpctx);

next:
	for(;;) {
		if ( prst->stack == NIL ) {
			close_spgist_print(prst);
			SRF_RETURN_DONE(funcctx);
		}

		CHECK_FOR_INTERRUPTS();

		s = (SPGistPrintStackElem*)linitial(prst->stack);
		prst->stack = list_delete_first(prst->stack);

		if (ItemPointerIsValid(&s->iptr))
			break;
		pfree(s);
	}

	do {
		Buffer				buffer;
		Page				page;
		SpGistDeadTuple		dtuple;
		ItemPointer			tid;
		BlockNumber			blkno = ItemPointerGetBlockNumber(&s->iptr);
		OffsetNumber		offset = ItemPointerGetOffsetNumber(&s->iptr);

		buffer = gevel_read_buffer(prst->index, blkno, prst->strategy);
		LockBuffer(buffer, BUFFER_LOCK_SHARE);

		page = BufferGetPage(buffer);
		if (PageIsNew(page) || SpGistPageIsDeleted(page) ||
			offset < FirstOffsetNumber || offset > PageGetMaxOffsetNumber(page)) {
			UnlockReleaseBuffer(buffer);
			pfree(s);
			goto next;
		}

		{
			ItemId iid = PageGetItemId(page, offset);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid)) {
				spgist_push_next_root_leaf(funcctx, prst, page, blkno, offset, s->level);
				UnlockReleaseBuffer(buffer);
				pfree(s);
				goto next;
			}
			dtuple = (SpGistDeadTuple) PageGetItem(page, iid);
		}

		if (s->nlabel == 0 && blkno < (BlockNumber) (PG_INT32_MAX / (MaxOffsetNumber + 1)))
		{
			uint32 visit_key = blkno * (MaxOffsetNumber + 1) + offset;
			if (bms_is_member((int) visit_key, prst->visited))
			{
				UnlockReleaseBuffer(buffer);
				pfree(s);
				goto next;
			}
			oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
			prst->visited = bms_add_member(prst->visited, (int) visit_key);
			MemoryContextSwitchTo(oldcontext);
		}

		if (dtuple->tupstate == SPGIST_REDIRECT) {
			ItemPointerData redir_ipd = ((SpGistDeadTuple)dtuple)->pointer;
			int level = s->level;
			spgist_push_next_root_leaf(funcctx, prst, page, blkno, offset, level);
			UnlockReleaseBuffer(buffer);
			pfree(s);
			pushSPGistPrint(funcctx, prst, &redir_ipd, level);
			goto next;
		}

		if (dtuple->tupstate != SPGIST_LIVE) {
			spgist_push_next_root_leaf(funcctx, prst, page, blkno, offset, s->level);
			UnlockReleaseBuffer(buffer);
			pfree(s);
			goto next;
		}

		if (SpGistPageIsLeaf(page)) {
			SpGistLeafTuple	leafTuple;

			spgist_push_next_root_leaf(funcctx, prst, page, blkno, offset, s->level);

			leafTuple = (SpGistLeafTuple)dtuple;

			if (!SpGistBlockIsRoot(blkno)) {
				OffsetNumber nextOffset = SGLT_GET_NEXTOFFSET(leafTuple);
				if (nextOffset != InvalidOffsetNumber && nextOffset <= PageGetMaxOffsetNumber(page)) {
					ItemPointerData next_ipd;
					ItemPointerSet(&next_ipd, blkno, nextOffset);
					pushSPGistPrint(funcctx, prst, &next_ipd, s->level);
				}
			}

			oldcontext = MemoryContextSwitchTo(prst->tmpctx);

			tid = palloc(sizeof(ItemPointerData));
			*tid = s->iptr;
			prst->dvalues[0] = PointerGetDatum(tid);
			prst->nulls[0] = false;
			prst->nulls[1] = true;
			prst->nulls[2] = true;
			prst->dvalues[3]  = Int32GetDatum(s->level);
			prst->nulls[3] = false;
			prst->nulls[4] = true;
			prst->nulls[5] = true;
			prst->nulls[6] = true;
			if (SpGistPageStoresNulls(page) || prst->state.attLeafType.type == VOIDOID) {
				prst->dvalues[7] = (Datum) 0;
				prst->nulls[7] = true;
			} else {
				prst->dvalues[7] = safe_spgist_datum(SGLTDATUM(leafTuple, &prst->state),
													 &prst->state.attLeafType);
				prst->nulls[7] = false;
			}

			if (prst->index->rd_att->natts > 1)
			{
				int k;

				spgDeformLeafTuple(leafTuple, prst->state.leafTupDesc,
								   prst->leafDatums, prst->leafNulls,
								   SpGistPageStoresNulls(page));
				for (k = 1; k < prst->index->rd_att->natts; k++)
				{
					if (prst->leafNulls[k])
					{
						prst->dvalues[7 + k] = (Datum) 0;
						prst->nulls[7 + k] = true;
					}
					else
					{
						Form_pg_attribute att = TupleDescAttr(prst->index->rd_att, k);
						prst->dvalues[7 + k] = safe_index_datum(prst->leafDatums[k], att);
						prst->nulls[7 + k] = false;
					}
				}
			}

			MemoryContextSwitchTo(oldcontext);
		} else {
			SpGistInnerTuple	innerTuple = (SpGistInnerTuple)dtuple;
			int					i;
			SpGistNodeTuple		node;

			SGITITERATE(innerTuple, i, node) {
				if (ItemPointerIsValid(&node->t_tid)) {
					if (i >= s->nlabel)
						break;
				}
			}

			if (i >= innerTuple->nNodes) {
				UnlockReleaseBuffer(buffer);
				pfree(s);
				goto next;
			}

			oldcontext = MemoryContextSwitchTo(prst->tmpctx);

			tid = palloc(sizeof(ItemPointerData));
			*tid = s->iptr;
			prst->dvalues[0] = PointerGetDatum(tid);
			prst->nulls[0] = false;
			prst->dvalues[1] = BoolGetDatum(innerTuple->allTheSame);
			prst->nulls[1] = false;
			prst->dvalues[2] = Int32GetDatum(i);
			prst->nulls[2] = false;
			prst->dvalues[3]  = Int32GetDatum(s->level);
			prst->nulls[3] = false;
			tid = palloc(sizeof(ItemPointerData));
			*tid = node->t_tid;
			prst->dvalues[4] = PointerGetDatum(tid);
			prst->nulls[4] = false;
			if (innerTuple->prefixSize > 0) {
				prst->dvalues[5]  = safe_spgist_datum(SGITDATUM(innerTuple, &prst->state),
													  &prst->state.attPrefixType);
				prst->nulls[5] = false;
			} else
				prst->nulls[5] = true;
			if (!innerTuple->allTheSame && OidIsValid(prst->state.config.labelType) && prst->state.config.labelType != VOIDOID && !IndexTupleHasNulls(node)) {
				prst->dvalues[6]  = safe_spgist_datum(SGNTDATUM(node, &prst->state),
													  &prst->state.attLabelType);
				prst->nulls[6] = false;
			} else
				prst->nulls[6] = true;
			prst->nulls[7] = true;
			{
				int k;
				for (k = 8; k < prst->natts; k++)
				{
					prst->dvalues[k] = (Datum) 0;
					prst->nulls[k] = true;
				}
			}

			MemoryContextSwitchTo(oldcontext);

			pushSPGistPrint(funcctx, prst, &node->t_tid, s->level + 1);
			s->nlabel = i + 1;
			oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
			prst->stack = lcons(s, prst->stack);
			MemoryContextSwitchTo(oldcontext);
			s = NULL;
		}

		UnlockReleaseBuffer(buffer);
		if (s) pfree(s);
	} while(0);

	{
		MemoryContext tupcontext = MemoryContextSwitchTo(prst->tmpctx);
		htuple = heap_form_tuple(funcctx->attinmeta->tupdesc, prst->dvalues, prst->nulls);
		result = HeapTupleGetDatum(htuple);
		MemoryContextSwitchTo(tupcontext);
	}

	SRF_RETURN_NEXT(funcctx, result);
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
		PageHeader	header;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_buffer(index, blkno, strategy);
		LockBuffer(buffer, BUFFER_LOCK_SHARE);

		page = BufferGetPage(buffer);
		header = (PageHeader)page;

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
				st->dataLeafFreeSpace += header->pd_upper - header->pd_lower;
				nlist = ginDataLeafPageCountItems(page);
				if (nlist > 0)
					st->dataLeafIptrsCount += nlist;
				else
					st->emptyDataPages++;
			}
			else
			{
				st->dataInnerPages++;
				st->dataInnerFreeSpace += header->pd_upper - header->pd_lower;
				st->dataInnerTuplesCount += GinPageGetOpaque(page)->maxoff;
			}
		}
		else
		{
			IndexTuple itup;
			OffsetNumber i, maxoff;

			maxoff = PageGetMaxOffsetNumber(page);

			st->entryPages++;
			if (GinPageIsLeaf(page))
			{
				st->entryLeafPages++;
				st->entryLeafFreeSpace += header->pd_upper - header->pd_lower;
				st->entryLeafTuplesCount += maxoff;
			}
			else
			{
				st->entryInnerPages++;
				st->entryInnerFreeSpace += header->pd_upper - header->pd_lower;
				st->entryInnerTuplesCount += maxoff;
			}

			for (i = 1; i <= maxoff; i++)
			{
				ItemId iid = PageGetItemId(page, i);

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;

				itup = (IndexTuple) PageGetItem(page, iid);

				if (GinPageIsLeaf(page))
				{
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
	text	   *res;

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

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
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
}BtreeIdxInfo;

/*
 * Depth-first search for btree
 * using for statistic data collection
 * and printing index values by level
 */
static void
btree_deep_search(Relation rel, int level,
		BlockNumber blk, BtreeIdxInfo *btreeIdxInfo, TreeCond cond, Bitmapset **visited)
{
	Page			page;
	IndexTuple		itup;
	ItemId			iid;
	OffsetNumber	i,
					maxoff;
	BTPageOpaque	opaque;
	Buffer			buffer;

	CHECK_FOR_INTERRUPTS();
	check_stack_depth();

	if (!BlockNumberIsValid(blk) || blk == P_NONE)
		return;

	if (bms_is_member(blk, *visited))
		return;
	*visited = bms_add_member(*visited, blk);

	buffer = gevel_bt_getbuf(rel, blk, btreeIdxInfo->idxInfo.strategy);
	if (!BufferIsValid(buffer))
		return;

	page = (Page) BufferGetPage(buffer);
	opaque = (BTPageOpaque) PageGetSpecialPointer(page);

	if (PageIsNew(page) || P_IGNORE(opaque))
	{
		_bt_relbuf(rel, buffer);
		return;
	}

	maxoff = PageGetMaxOffsetNumber(page);

	switch (cond)
	{
		case stat:
		{
			int		exactFree = (int) PageGetExactFreeSpace(page);
			int		used = ((int) BTREE_USABLE_PAGESIZE > exactFree) ? ((int) BTREE_USABLE_PAGESIZE - exactFree) : 0;
			bool	isLeaf = P_ISLEAF(opaque);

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
				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid) || ItemIdIsDead(iid))
				{
					btreeIdxInfo->idxStat.numinvalidtuple++;
					btreeIdxInfo->idxStat.numtuple++;
					continue;
				}
				if (isLeaf)
				{
					int npost;
					itup = (IndexTuple) PageGetItem(page, iid);
					npost = BTreeTupleIsPosting(itup) ? BTreeTupleGetNPosting(itup) : 1;
					btreeIdxInfo->idxStat.numleaftuple += npost;
					btreeIdxInfo->idxStat.numtuple += npost;
				}
				else
				{
					btreeIdxInfo->idxStat.numtuple++;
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

	if (!P_ISLEAF(opaque) && ((level < btreeIdxInfo->idxInfo.maxlevel)
			||(btreeIdxInfo->idxInfo.maxlevel<0)))
	{
		int nchildren = 0;
		BlockNumber *children = (BlockNumber *) palloc(sizeof(BlockNumber) * (maxoff + 1));

		for (i = P_FIRSTDATAKEY(opaque); i <= maxoff; i = OffsetNumberNext(i))
		{
			iid = PageGetItemId(page, i);

			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
			{
				if (cond == print)
					btreeIdxInfo->idxStat.numinvalidtuple++;
				continue;
			}

			itup = (IndexTuple) PageGetItem(page, iid);
			children[nchildren++] = BTreeTupleGetDownLink(itup);
		}
		_bt_relbuf(rel, buffer);

		for (i = 0; i < nchildren; i++)
			btree_deep_search(rel, level + 1, children[i], btreeIdxInfo, cond, visited);

		pfree(children);
	}
	else
	{
		_bt_relbuf(rel, buffer);
	}
}

static void
gevel_compute_btree_stat(Relation index, BtreeIdxInfo *btreeIdxInfo, BlockNumber *rootBlkOut)
{
	BlockNumber rootBlk = P_NONE;

	memset(btreeIdxInfo, 0, sizeof(BtreeIdxInfo));
	btreeIdxInfo->idxInfo.maxlevel = -1;

	if (RelationGetNumberOfBlocks(index) > 0)
	{
		Buffer		rootbuf = _bt_gettrueroot(index);
		Bitmapset  *visited = NULL;

		if (BufferIsValid(rootbuf))
		{
			rootBlk = BufferGetBlockNumber(rootbuf);
			UnlockReleaseBuffer(rootbuf);
		}

		if (rootBlk != P_NONE)
		{
			btreeIdxInfo->idxInfo.strategy = GetAccessStrategy(BAS_BULKREAD);
			btree_deep_search(index, 0, rootBlk, btreeIdxInfo, stat, &visited);
			FreeAccessStrategy(btreeIdxInfo->idxInfo.strategy);
		}
		bms_free(visited);
	}

	*rootBlkOut = rootBlk;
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
	Oid			relOid = gevel_resolve_index_oid(fcinfo);
	Relation	index = btree_index_open(relOid);
	BtreeIdxInfo btreeIdxInfo;
	BlockNumber rootBlk = P_NONE;
	StringInfoData out;
	text	   *res;

	gevel_compute_btree_stat(index, &btreeIdxInfo, &rootBlk);
	btree_index_close(index);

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
		(rootBlk == P_NONE) ? 0 : btreeIdxInfo.idxStat.level+1,
		btreeIdxInfo.idxStat.numpages,
		btreeIdxInfo.idxStat.numleafpages,
		btreeIdxInfo.idxStat.numtuple,
		btreeIdxInfo.idxStat.numinvalidtuple,
		btreeIdxInfo.idxStat.numleaftuple,
		btreeIdxInfo.idxStat.tuplesize,
		btreeIdxInfo.idxStat.leaftuplesize,
		btreeIdxInfo.idxStat.totalsize);

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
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
		BlockNumber		rootBlk = P_NONE;
		Datum			values[10];
		bool			nulls[10];

		gevel_compute_btree_stat(index, &btreeIdxInfo, &rootBlk);
		btree_index_close(index);

		memset(nulls, false, sizeof(nulls));
		values[0] = ObjectIdGetDatum(idxOid);
		values[1] = Int32GetDatum((rootBlk == P_NONE) ? 0 : btreeIdxInfo.idxStat.level + 1);
		values[2] = Int64GetDatum((int64) btreeIdxInfo.idxStat.numpages);
		values[3] = Int64GetDatum((int64) btreeIdxInfo.idxStat.numleafpages);
		values[4] = Int64GetDatum((int64) btreeIdxInfo.idxStat.numtuple);
		values[5] = Int64GetDatum((int64) btreeIdxInfo.idxStat.numinvalidtuple);
		values[6] = Int64GetDatum((int64) btreeIdxInfo.idxStat.numleaftuple);
		values[7] = Int64GetDatum((int64) btreeIdxInfo.idxStat.tuplesize);
		values[8] = Int64GetDatum((int64) btreeIdxInfo.idxStat.leaftuplesize);
		values[9] = Int64GetDatum((int64) btreeIdxInfo.idxStat.totalsize);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	list_free(indexes);
	return (Datum) 0;
}

typedef struct BtPItem
{
	BlockNumber	   blk;
	OffsetNumber   offset;
	int			   posting_idx;
	int			   level;
	struct BtPItem *next;
} BtPItem;

typedef struct
{
	Relation index;
	Datum	 *dvalues;
	bool	 *nulls;
	BtPItem	 *item;
	Bitmapset *visited;
	bool	 include_tids;
	BufferAccessStrategy strategy;
	MemoryContext tmpctx;
} BtTypeStorage;

static BtPItem*
pushBtPPage( FuncCallContext *funcctx, BlockNumber blk, int level )
{
	BtPItem		  *nitem;
	MemoryContext oldcontext;
	BtTypeStorage *st = (BtTypeStorage*)(funcctx->user_fctx);

	if (RelationGetNumberOfBlocks(st->index) <= blk)
		return st->item;

	if (bms_is_member(blk, st->visited))
		return st->item;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);
	st->visited = bms_add_member(st->visited, blk);
	nitem = (BtPItem*)palloc( sizeof(BtPItem) );
	nitem->blk = blk;
	nitem->offset = InvalidOffsetNumber;
	nitem->posting_idx = 0;
	nitem->level = level;
	nitem->next = st->item;
	st->item = nitem;

	MemoryContextSwitchTo(oldcontext);

	return nitem;
}

static BtPItem*
popBtPPage( FuncCallContext *funcctx )
{
	BtTypeStorage *st = (BtTypeStorage*)(funcctx->user_fctx);
	BtPItem  *oitem;

	if (st == NULL || st->item == NULL)
		return NULL;

	oitem = st->item;
	st->item = oitem->next;

	pfree( oitem );
	return st->item;
}

static void btree_close_call(FuncCallContext *funcctx);

static void
btree_print_cleanup_callback(void *arg)
{
	FuncCallContext *funcctx = (FuncCallContext *) arg;
	btree_close_call(funcctx);
}

static void
btree_close_call( FuncCallContext  *funcctx )
{
	BtTypeStorage *st = (BtTypeStorage*)(funcctx->user_fctx);
	if (!st)
		return;

	if (!IsAbortedTransactionBlockState())
	{
		while (st->item)
			popBtPPage(funcctx);

		if (st->visited)
		{
			bms_free(st->visited);
			st->visited = NULL;
		}
		if (st->strategy)
		{
			FreeAccessStrategy(st->strategy);
			st->strategy = NULL;
		}
		if (st->index != NULL)
		{
			btree_index_close(st->index);
			st->index = NULL;
		}
	}
	else
	{
		st->item = NULL;
		st->visited = NULL;
		st->strategy = NULL;
		st->index = NULL;
	}

	if (st->dvalues)
	{
		pfree(st->dvalues);
		st->dvalues = NULL;
	}
	if (st->nulls)
	{
		pfree(st->nulls);
		st->nulls = NULL;
	}
	funcctx->user_fctx = NULL;
}

/*
 * Settings for first call of btree_print
 * Sets the current memory context
 */
static void
btree_setup_firstcall(FuncCallContext *funcctx, Oid relOid, ReturnSetInfo *rsinfo)
{
	MemoryContext oldcontext;
	BtTypeStorage *st;
	TupleDesc	 tupdesc;
	char		  attname[NAMEDATALEN];
	int			  i;
	int			  natts;
	bool		  include_tids = false;
	BlockNumber   blk;
	Buffer		  buffer;
	MemoryContextCallback *cb;

	oldcontext = MemoryContextSwitchTo(funcctx->multi_call_memory_ctx);

	st=(BtTypeStorage*)palloc( sizeof(BtTypeStorage) );
	memset(st,0,sizeof(BtTypeStorage));
	st->index = btree_index_open(relOid);
	st->item = NULL;
	st->tmpctx = AllocSetContextCreate(funcctx->multi_call_memory_ctx,
									   "btree_print_per_tuple",
									   ALLOCSET_DEFAULT_SIZES);
	st->strategy = GetAccessStrategy(BAS_BULKREAD);

	if (rsinfo && IsA(rsinfo, ReturnSetInfo) && rsinfo->expectedDesc != NULL &&
		rsinfo->expectedDesc->natts == st->index->rd_att->natts + 4)
		include_tids = true;

	st->include_tids = include_tids;
	natts = st->index->rd_att->natts + (include_tids ? 4 : 2);
	funcctx->user_fctx = (void*)st;

	tupdesc = CreateTemplateTupleDesc(natts);
	TupleDescInitEntry(tupdesc, 1, "level", INT4OID, -1, 0);
	TupleDescInitEntry(tupdesc, 2, "valid", BOOLOID, -1, 0);
	for (i = 0; i < st->index->rd_att->natts; i++)
	{
		sprintf(attname, "z%d", i+2);
		TupleDescInitEntry(
			tupdesc,
			i+3,
			attname,
			TS_GET_TYPEVAL(st, i, atttypid),
			TS_GET_TYPEVAL(st, i, atttypmod),
			TS_GET_TYPEVAL(st, i, attndims) );
	}
	if (include_tids)
	{
		TupleDescInitEntry(tupdesc, st->index->rd_att->natts + 3, "tid", TIDOID, -1, 0);
		TupleDescInitEntry(tupdesc, st->index->rd_att->natts + 4, "target_tid", TIDOID, -1, 0);
	}
#if PG_VERSION_NUM >= 190000
	TupleDescFinalize(tupdesc);
#endif
	BlessTupleDesc(tupdesc);

	st->dvalues = (Datum *) palloc(natts * sizeof(Datum));
	st->nulls = palloc(natts * sizeof(*st->nulls));

	funcctx->attinmeta = TupleDescGetAttInMetadata(tupdesc);

	cb = (MemoryContextCallback *) palloc(sizeof(MemoryContextCallback));
	cb->func = btree_print_cleanup_callback;
	cb->arg = (void *) funcctx;
	MemoryContextRegisterResetCallback(funcctx->multi_call_memory_ctx, cb);

	if (RelationGetNumberOfBlocks(st->index) > 0)
	{
		buffer = _bt_gettrueroot(st->index);
		if (BufferIsValid(buffer))
		{
			blk = BufferGetBlockNumber(buffer);
			UnlockReleaseBuffer(buffer);

			MemoryContextSwitchTo(oldcontext);

			pushBtPPage(funcctx, blk, 1);
			return;
		}
	}

	MemoryContextSwitchTo(oldcontext);
	st->item = NULL;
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
	BtreeIdxInfo btreeIdxInfo;
	BlockNumber		rootBlk = P_NONE;
	text		   *res;

	/*
	 *  If we use MAXLEVEL is not used in SELECT btree_tree(INDEXNAME),
	 *  info.maxlevel set to -1
	 *  If MAXLEVEL is used in btree_tree call, set info.maxlevel = MAXLEVEL
	 */
	memset(&btreeIdxInfo.idxStat, 0, sizeof(IdxStat));
	btreeIdxInfo.idxInfo.maxlevel = ( PG_NARGS() > 1 ) ? PG_GETARG_INT32(1) : -1;
	initStringInfo(&btreeIdxInfo.idxInfo.out);

	if (RelationGetNumberOfBlocks(index) > 0)
	{
		Buffer		rootbuf = _bt_gettrueroot(index);
		Bitmapset  *visited = NULL;

		if (BufferIsValid(rootbuf))
		{
			rootBlk = BufferGetBlockNumber(rootbuf);
			UnlockReleaseBuffer(rootbuf);
		}

		if (rootBlk != P_NONE)
		{
			btreeIdxInfo.idxInfo.strategy = GetAccessStrategy(BAS_BULKREAD);
			btree_deep_search(index, 0, rootBlk, &btreeIdxInfo, print, &visited);
			FreeAccessStrategy(btreeIdxInfo.idxInfo.strategy);
		}
		bms_free(visited);
	}

	btree_index_close(index);

	res = cstring_to_text_with_len(btreeIdxInfo.idxInfo.out.data,
								   btreeIdxInfo.idxInfo.out.len);
	pfree(btreeIdxInfo.idxInfo.out.data);
	PG_RETURN_TEXT_P(res);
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
	FuncCallContext *funcctx;
	BtTypeStorage   *st;
	ItemId		  iid;
	IndexTuple	  ituple;
	HeapTuple	   htuple;
	int				i;
	bool			isnull;
	BTPageOpaque	opaque;
	Datum			result=(Datum)0;
	MemoryContext	oldcontext;

	if (SRF_IS_FIRSTCALL())
	{
		Oid relOid = gevel_resolve_index_oid(fcinfo);
		funcctx = SRF_FIRSTCALL_INIT();
		btree_setup_firstcall(funcctx, relOid, (ReturnSetInfo *) fcinfo->resultinfo);
	}

	funcctx = SRF_PERCALL_SETUP();
	st = (BtTypeStorage*)(funcctx->user_fctx);

	CHECK_FOR_INTERRUPTS();

	if ( !st || !st->item )
	{
		btree_close_call(funcctx);
		SRF_RETURN_DONE(funcctx);
	}

	/* Reset per-tuple memory context from previous iteration (Fix 2) */
	MemoryContextReset(st->tmpctx);

	while (st->item != NULL)
	{
		Buffer buffer = gevel_bt_getbuf(st->index, st->item->blk, st->strategy);
		Page page = BufferGetPage(buffer);
		bool isLeaf;
		BlockNumber downlink = InvalidBlockNumber;
		int current_level;

		opaque = (BTPageOpaque) PageGetSpecialPointer(page);

		if (st->item->offset == InvalidOffsetNumber)
			st->item->offset = P_FIRSTDATAKEY(opaque);

		if (PageIsNew(page) || P_IGNORE(opaque) || st->item->offset > PageGetMaxOffsetNumber(page))
		{
			_bt_relbuf(st->index, buffer);
			popBtPPage(funcctx);
			continue;
		}

		iid = PageGetItemId(page, st->item->offset);
		if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
		{
			st->item->offset = OffsetNumberNext(st->item->offset);
			_bt_relbuf(st->index, buffer);
			continue;
		}

		ituple = (IndexTuple) PageGetItem(page, iid);
		isLeaf = P_ISLEAF(opaque);
		if (!isLeaf)
			downlink = BTreeTupleGetDownLink(ituple);
		current_level = st->item->level;

		/* Switch to per-tuple memory context for datum detoasting/copying */
		oldcontext = MemoryContextSwitchTo(st->tmpctx);

		st->dvalues[0] = Int32GetDatum(current_level);
		st->nulls[0] = false;
		st->dvalues[1] = BoolGetDatum(!ItemIdIsDead(iid));
		st->nulls[1] = false;

		for (i = 2; i < st->index->rd_att->natts + 2; i++)
		{
			int tup_natts = BTreeTupleGetNAtts(ituple, st->index);

			if (i - 1 > tup_natts)
			{
				st->dvalues[i] = (Datum) 0;
				st->nulls[i] = true;
			}
			else
			{
				Datum val = index_getattr(ituple, i - 1, st->index->rd_att, &isnull);
				if (isnull)
				{
					st->dvalues[i] = (Datum) 0;
					st->nulls[i] = true;
				}
				else
				{
					/* Fix 5: detoast & safe copy into tmpctx */
					Form_pg_attribute att = INDEX_GET_ATTR(st->index, i - 2);
					st->dvalues[i] = safe_index_datum(val, att);
					st->nulls[i] = false;
				}
			}
		}

		if (st->include_tids)
		{
			int			base = st->index->rd_att->natts + 2;
			ItemPointer tup_tid = (ItemPointer) palloc(sizeof(ItemPointerData));
			ItemPointer target_tid = (ItemPointer) palloc(sizeof(ItemPointerData));

			ItemPointerSet(tup_tid, st->item->blk, st->item->offset);
			if (!isLeaf)
				ItemPointerSet(target_tid, downlink, 0);
			else if (BTreeTupleIsPosting(ituple))
				*target_tid = *BTreeTupleGetPostingN(ituple, st->item->posting_idx);
			else
				*target_tid = ituple->t_tid;

			st->dvalues[base] = PointerGetDatum(tup_tid);
			st->nulls[base] = false;
			st->dvalues[base + 1] = PointerGetDatum(target_tid);
			st->nulls[base + 1] = false;
		}

		/* Advance offset or posting index */
		if (isLeaf && BTreeTupleIsPosting(ituple) &&
			st->item->posting_idx + 1 < BTreeTupleGetNPosting(ituple))
		{
			st->item->posting_idx++;
		}
		else
		{
			st->item->posting_idx = 0;
			st->item->offset = OffsetNumberNext(st->item->offset);
		}

		/* Fix 3: Release buffer lock and pin BEFORE yielding control! */
		_bt_relbuf(st->index, buffer);

		/* If non-leaf, push downlink child page onto the stack */
		if (!isLeaf && BlockNumberIsValid(downlink))
			pushBtPPage(funcctx, downlink, current_level + 1);

		htuple = heap_form_tuple(funcctx->attinmeta->tupdesc, st->dvalues, st->nulls);
		result = HeapTupleGetDatum(htuple);

		MemoryContextSwitchTo(oldcontext);

		SRF_RETURN_NEXT(funcctx, result);
	}

	btree_close_call(funcctx);
	SRF_RETURN_DONE(funcctx);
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
		}
		else
			/* Unsummarized heap page range */
			st->numUnsummarizedRanges++;

		if (BufferIsValid(buf))
			LockBuffer(buf, BUFFER_LOCK_UNLOCK);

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
	Oid			heapOid;
	BrinPageStat st;
	StringInfoData out;
	text	   *res;

	if (get_rel_relkind(indexOid) == RELKIND_PARTITIONED_INDEX)
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
			 get_rel_name(indexOid));

	heapOid = IndexGetRelation(indexOid, true);
	if (!OidIsValid(heapOid))
	{
		char *relname = get_rel_name(indexOid);
		elog(ERROR, "\"%s\" is not an index", relname ? relname : "unknown");
	}

	/* Strict lock hierarchy: table first, then index */
	heapRel = table_open(heapOid, AccessShareLock);
	index = brin_index_open(indexOid);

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

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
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
		Oid				heapOid = IndexGetRelation(idxOid, true);
		Relation		heapRel;
		Relation		index;
		BrinPageStat	st;
		Datum			values[7];
		bool			nulls[7];

		if (!OidIsValid(heapOid))
			continue;

		/* Strict lock hierarchy: table first, then index */
		heapRel = table_open(heapOid, AccessShareLock);
		index = brin_index_open(idxOid);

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
 * Format decoded BRIN column summary values into buf.
 */
static void
format_brin_tuple_values(StringInfo buf, BrinDesc *bdesc, BrinTuple *tup, BrinMemTuple *dtup)
{
	int col;

	if (BrinTupleIsPlaceholder(tup) || BrinTupleIsEmptyRange(tup))
	{
		appendStringInfoString(buf, "-");
		return;
	}

	brin_deform_tuple(bdesc, tup, dtup);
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
		}
		else
		{
			int j;

			appendStringInfoChar(buf, '[');
			for (j = 0; j < opcinfo->oi_nstored; j++)
			{
				Oid typoid = opcinfo->oi_typcache[j]->type_id;
				Oid typoutput;
				bool typisvarlena;
				char *valstr;

				if (j > 0)
					appendStringInfoString(buf, ", ");
				getTypeOutputInfo(typoid, &typoutput, &typisvarlena);
				valstr = OidOutputFunctionCall(typoutput, bval->bv_values[j]);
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

/*
 * Print BRIN page range summary status and decoded tuples from revmap
 */
PG_FUNCTION_INFO_V1(brin_print);
Datum brin_print(PG_FUNCTION_ARGS);
Datum
brin_print(PG_FUNCTION_ARGS)
{
	Oid			indexOid = gevel_resolve_index_oid(fcinfo);
	Relation	index;
	BlockNumber heapBlk;
	BlockNumber numBlocks;
	BlockNumber pagesPerRange;
	BrinRevmap *revmap;
	BrinDesc   *bdesc;
	BrinMemTuple *dtup;
	Relation	heapRel;
	Oid			heapOid;
	Buffer		buf = InvalidBuffer;
	StringInfoData out;
	text	   *res;

	if (get_rel_relkind(indexOid) == RELKIND_PARTITIONED_INDEX)
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
			 get_rel_name(indexOid));

	heapOid = IndexGetRelation(indexOid, true);
	if (!OidIsValid(heapOid))
	{
		char *relname = get_rel_name(indexOid);
		elog(ERROR, "\"%s\" is not an index", relname ? relname : "unknown");
	}

	/* Strict lock hierarchy: table first, then index */
	heapRel = table_open(heapOid, AccessShareLock);
	index = brin_index_open(indexOid);

	/* Determine range of pages to process */
	numBlocks = RelationGetNumberOfBlocks(heapRel);
	revmap = GEVEL_BRIN_REVMAP_INIT(index, &pagesPerRange);
	bdesc = brin_build_desc(index);
	dtup = brin_new_memtuple(bdesc);

	initStringInfo(&out);

	for (heapBlk = 0; heapBlk < numBlocks; )
	{
		BlockNumber rangeEndBlk;
		BrinTuple  *tup;
		OffsetNumber off = InvalidOffsetNumber;
		Size		tupSize = 0;

		CHECK_FOR_INTERRUPTS();

		if (numBlocks - heapBlk < pagesPerRange)
			rangeEndBlk = numBlocks - heapBlk;
		else
			rangeEndBlk = pagesPerRange;

		tup = GEVEL_BRIN_GET_TUPLE(revmap, heapBlk, &buf, &off, &tupSize,
								   BUFFER_LOCK_SHARE);

		if (tup)
		{
			StringInfoData vals;

			initStringInfo(&vals);
			format_brin_tuple_values(&vals, bdesc, tup, dtup);

			appendStringInfo(&out,
							 "Start block: %u; end block: %u; summarized: yes; tid: (%u,%u); size: %zu; placeholder: %s; empty: %s; values: %s\n",
							 heapBlk,
							 heapBlk + rangeEndBlk - 1,
							 BufferGetBlockNumber(buf),
							 off,
							 tupSize,
							 BrinTupleIsPlaceholder(tup) ? "true" : "false",
							 BrinTupleIsEmptyRange(tup) ? "true" : "false",
							 vals.data);
			pfree(vals.data);
		}
		else
		{
			appendStringInfo(&out,
							 "Start block: %u; end block: %u; summarized: no\n",
							 heapBlk,
							 heapBlk + rangeEndBlk - 1);
		}

		if (BufferIsValid(buf))
			LockBuffer(buf, BUFFER_LOCK_UNLOCK);

		if (numBlocks - heapBlk <= pagesPerRange)
			break;
		heapBlk += pagesPerRange;
	}

	if (BufferIsValid(buf))
		ReleaseBuffer(buf);

	MemoryContextDelete(dtup->bt_context);
	pfree(dtup);
	brin_free_desc(bdesc);
	brinRevmapTerminate(revmap);
	brin_index_close(index);
	table_close(heapRel, AccessShareLock);

	res = cstring_to_text_with_len(out.data, out.len);
	pfree(out.data);
	PG_RETURN_TEXT_P(res);
}

PG_FUNCTION_INFO_V1(brin_print_record);
Datum brin_print_record(PG_FUNCTION_ARGS);
Datum
brin_print_record(PG_FUNCTION_ARGS)
{
	Oid				indexOid = gevel_resolve_index_oid(fcinfo);
	ReturnSetInfo  *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Relation		index;
	Relation		heapRel;
	Oid				heapOid;
	BlockNumber		heapBlk;
	BlockNumber		numBlocks;
	BlockNumber		pagesPerRange;
	BrinRevmap	   *revmap;
	BrinDesc	   *bdesc;
	BrinMemTuple   *dtup;
	Buffer			buf = InvalidBuffer;

	InitMaterializedSRF(fcinfo, 0);

	if (get_rel_relkind(indexOid) == RELKIND_PARTITIONED_INDEX)
		elog(ERROR, "\"%s\" is a partitioned index; inspect individual partition indexes instead",
			 get_rel_name(indexOid));

	heapOid = IndexGetRelation(indexOid, true);
	if (!OidIsValid(heapOid))
	{
		char *relname = get_rel_name(indexOid);
		elog(ERROR, "\"%s\" is not an index", relname ? relname : "unknown");
	}

	/* Strict lock hierarchy: table first, then index */
	heapRel = table_open(heapOid, AccessShareLock);
	index = brin_index_open(indexOid);

	numBlocks = RelationGetNumberOfBlocks(heapRel);
	revmap = GEVEL_BRIN_REVMAP_INIT(index, &pagesPerRange);
	bdesc = brin_build_desc(index);
	dtup = brin_new_memtuple(bdesc);

	for (heapBlk = 0; heapBlk < numBlocks; )
	{
		BlockNumber rangeEndBlk;
		BrinTuple  *tup;
		OffsetNumber off = InvalidOffsetNumber;
		Size		tupSize = 0;
		Datum		values[8];
		bool		nulls[8];

		CHECK_FOR_INTERRUPTS();

		if (numBlocks - heapBlk < pagesPerRange)
			rangeEndBlk = numBlocks - heapBlk;
		else
			rangeEndBlk = pagesPerRange;

		tup = GEVEL_BRIN_GET_TUPLE(revmap, heapBlk, &buf, &off, &tupSize,
								   BUFFER_LOCK_SHARE);

		memset(nulls, false, sizeof(nulls));
		values[0] = Int64GetDatum((int64) heapBlk);
		values[1] = Int64GetDatum((int64) (heapBlk + rangeEndBlk - 1));

		if (tup)
		{
			ItemPointer tup_tid = (ItemPointer) palloc(sizeof(ItemPointerData));
			bool		is_placeholder = BrinTupleIsPlaceholder(tup);
			bool		is_empty = BrinTupleIsEmptyRange(tup);

			ItemPointerSet(tup_tid, BufferGetBlockNumber(buf), off);
			values[2] = BoolGetDatum(true);
			values[3] = PointerGetDatum(tup_tid);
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
				StringInfoData vals;

				initStringInfo(&vals);
				format_brin_tuple_values(&vals, bdesc, tup, dtup);
				values[7] = CStringGetTextDatum(vals.data);
				pfree(vals.data);
			}
		}
		else
		{
			values[2] = BoolGetDatum(false);
			nulls[3] = true;
			nulls[4] = true;
			nulls[5] = true;
			nulls[6] = true;
			nulls[7] = true;
		}

		if (BufferIsValid(buf))
			LockBuffer(buf, BUFFER_LOCK_UNLOCK);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);

		if (numBlocks - heapBlk <= pagesPerRange)
			break;
		heapBlk += pagesPerRange;
	}

	if (BufferIsValid(buf))
		ReleaseBuffer(buf);

	MemoryContextDelete(dtup->bt_context);
	pfree(dtup);
	brin_free_desc(bdesc);
	brinRevmapTerminate(revmap);
	brin_index_close(index);
	table_close(heapRel, AccessShareLock);

	return (Datum) 0;
}
