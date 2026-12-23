#include "postgres.h"

#include "access/gin_private.h"
#include "access/table.h"
#include "catalog/pg_am.h"
#include "catalog/pg_type.h"
#include "miscadmin.h"
#include "nodes/tidbitmap.h"
#include "tsearch/ts_utils.h"
#include "utils/fmgroids.h"
#include "utils/memutils.h"
#include "utils/snapmgr.h"
#include "utils/tuplestore.h"

#include "gevel.h"

static uint64
gevel_gin_data_leaf_count_items(Relation index, BlockNumber blkno, Page page)
{
	if (GinPageIsCompressed(page))
	{
		char	   *ptr = (char *) GinDataLeafPageGetPostingList(page);
		char	   *endptr = (char *) page + ((PageHeader) page)->pd_lower;
		uint64		count = 0;

		while (ptr < endptr)
		{
			GinPostingList *seg = (GinPostingList *) ptr;
			int			i;

			if ((char *) GinNextPostingListSegment(seg) > endptr)
				gevel_report_corruption(index, blkno, "corrupted posting list");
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

/*
 * Number of TIDs present in both sorted arrays.  *bpos is the position in b to
 * go on from, for a caller that has the next part of a for the same b.
 */
static int
gevel_gin_count_tid_matches(const ItemPointerData *a, int na,
							const ItemPointerData *b, int nb, int *bpos)
{
	int			i = 0;
	int			j = *bpos;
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
	*bpos = j;
	return n;
}

/* Size of the posting list in a leaf entry tuple */
static Size
gevel_gin_posting_size(Relation index, BlockNumber blkno, IndexTuple itup)
{
	Size		offset = GinGetPostingOffset(itup);
	Size		size = 0;

	if (offset > IndexTupleSize(itup))
		gevel_report_corruption(index, blkno, "corrupted posting list");
	if (GinGetNPosting(itup) > 0)
		size = GinItupIsCompressed(itup)
			? SizeOfGinPostingList((GinPostingList *) GinGetPosting(itup))
			: GinGetNPosting(itup) * sizeof(ItemPointerData);
	if (offset + size > IndexTupleSize(itup))
		gevel_report_corruption(index, blkno, "corrupted posting list");
	return size;
}

/* gintuple_get_attrnum() that makes sure that there is such a column */
static OffsetNumber
gevel_gin_get_attrnum(Relation index, BlockNumber blkno, GinState *ginstate, IndexTuple itup)
{
	OffsetNumber attnum;
	bool		isnull;

	if (ginstate->oneCol)
		return FirstOffsetNumber;
	attnum = DatumGetUInt16(index_getattr(itup, 1, ginstate->tupdesc[0], &isnull));
	if (isnull || attnum < FirstOffsetNumber || attnum > index->rd_att->natts)
		gevel_report_corruption(index, blkno, "corrupted tuple");
	return attnum;
}

/* gintuple_get_key() that makes sure that the key ends inside the tuple */
static Datum
gevel_gin_get_key(Relation index, BlockNumber blkno, GinState *ginstate,
				  OffsetNumber attnum, IndexTuple itup, GinNullCategory *category)
{
	Form_pg_attribute att = INDEX_GET_ATTR(index, attnum - 1);
	Datum		key = gintuple_get_key(ginstate, itup, category);

	if (*category == GIN_CAT_NORM_KEY && !att->attbyval &&
		gevel_value_size(DatumGetPointer(key), (char *) itup + IndexTupleSize(itup), att->attlen) == 0)
		gevel_report_corruption(index, blkno, "corrupted tuple");
	return key;
}

/*
 * Count the heap TIDs of a posting tree; with probe (sorted heap TIDs), also
 * count in *nmatched how many of them are in the tree.
 *
 * ginScanBeginPostingTree() is not used to find the first leaf: it never
 * returns, not even for a cancel, if a link leads to an unwritten page.
 */
static int32
gevel_gin_count_posting_tree(Relation index, BlockNumber blkno,
							 BufferAccessStrategy strategy,
							 const ItemPointerData *probe, int nprobe,
							 int *nmatched)
{
	uint64				totalRows = 0;
	gevel_visited_hash *visited = gevel_visited_init(16);
	PGAlignedBlock		pageCopy;
	Page				page = (Page) pageCopy.data;
	int					probepos = 0;

	/* Down to the leftmost leaf, then along the right links */
	while (blkno != InvalidBlockNumber)
	{
		CHECK_FOR_INTERRUPTS();

		gevel_read_page(index, blkno, sizeof(GinPageOpaqueData), strategy, page);
		if (!GinPageIsData(page) || gevel_visited_mark(visited, blkno))
			gevel_report_corruption(index, blkno, "corrupted posting tree");

		if (!GinPageIsLeaf(page))
		{
			blkno = PostingItemGetBlockNumber(GinDataPageGetPostingItem(page, FirstOffsetNumber));
			continue;
		}

		if (!GinPageIsDeleted(page))
		{
			totalRows += gevel_gin_data_leaf_count_items(index, blkno, page);
			if (probe != NULL)
			{
				ItemPointerData minItem;
				ItemPointer items;
				int			nitems;

				ItemPointerSetMin(&minItem);
				items = GinDataLeafPageGetItems(page, &nitems, minItem);
				*nmatched += gevel_gin_count_tid_matches(items, nitems, probe, nprobe, &probepos);
				if (items != NULL)
					pfree(items);
			}
		}
		blkno = GinPageGetOpaque(page)->rightlink;
	}
	gevel_visited_free(visited);
	return (totalRows > PG_INT32_MAX) ? PG_INT32_MAX : (int32) totalRows;
}

/* Copy a page of the entry tree; a walk never comes to the same one twice */
static void
gevel_gin_read_entry_page(Relation index, BlockNumber blkno,
						  BufferAccessStrategy strategy,
						  gevel_visited_hash *visited_entry, Page page)
{
	gevel_read_page(index, blkno, sizeof(GinPageOpaqueData), strategy, page);
	if (gevel_visited_mark(visited_entry, blkno))
		gevel_report_corruption(index, blkno, "a loop of links");
	gevel_check_items(index, blkno, page);
}

/*
 * Descend internal GIN entry pages using binary search on target_attnum
 * and copy the first leaf page into page.  Returns its block number.
 */
static BlockNumber
gevel_gin_find_first_leaf(Relation index, GinState *ginstate,
						  OffsetNumber target_attnum,
						  BufferAccessStrategy strategy,
						  gevel_visited_hash *visited_entry, Page page)
{
	BlockNumber blkno = GIN_ROOT_BLKNO;

	for (;;)
	{
		OffsetNumber	maxoff;
		OffsetNumber	chosen_off = InvalidOffsetNumber;
		bool			rightmost;
		IndexTuple		itup;

		CHECK_FOR_INTERRUPTS();

		gevel_gin_read_entry_page(index, blkno, strategy, visited_entry, page);
		if (GinPageIsLeaf(page))
			return blkno;

		maxoff = PageGetMaxOffsetNumber(page);
		if (maxoff < FirstOffsetNumber)
			gevel_report_corruption(index, blkno, "corrupted page");
		rightmost = GinPageRightMost(page);

		if (target_attnum == FirstOffsetNumber)
			chosen_off = FirstOffsetNumber;
		else
		{
			OffsetNumber	lo = FirstOffsetNumber;
			OffsetNumber	hi = rightmost ? (maxoff - 1) : maxoff;

			while (lo <= hi)
			{
				OffsetNumber	mid = lo + (hi - lo) / 2;

				itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, mid));
				if (gevel_gin_get_attrnum(index, blkno, ginstate, itup) >= target_attnum)
				{
					chosen_off = mid;
					hi = mid - 1;
				}
				else
					lo = mid + 1;
			}

			if (chosen_off == InvalidOffsetNumber)
			{
				if (!rightmost)
				{
					blkno = GinPageGetOpaque(page)->rightlink;
					continue;
				}
				chosen_off = maxoff;
			}
		}

		itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, chosen_off));
		blkno = GinItemPointerGetBlockNumber(&itup->t_tid);
	}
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
						  BufferAccessStrategy strategy, int *nkeys)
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
	if (blkno == InvalidBlockNumber)
	{
		UnlockReleaseBuffer(metabuf);
		return NULL;
	}
	if (blkno == GIN_METAPAGE_BLKNO)
		gevel_report_corruption(index, GIN_METAPAGE_BLKNO, "corrupted page");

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
		Buffer		nextbuf;

		gevel_check_page(index, blkno, page, sizeof(GinPageOpaqueData));
		if (!GinPageIsList(page))
			gevel_report_corruption(index, blkno, "corrupted pending list");
		gevel_check_items(index, blkno, page);

		maxoff = PageGetMaxOffsetNumber(page);
		for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
		{
			IndexTuple	itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, off));

			if (gevel_gin_get_attrnum(index, blkno, ginstate, itup) != attnum)
				continue;

			if (nitems == cap)
			{
				cap *= 2;
				keys = (GevelGinPendingKey *) repalloc_huge(keys, sizeof(GevelGinPendingKey) * cap);
			}
			itup = CopyIndexTuple(itup);
			keys[nitems].key = gevel_gin_get_key(index, blkno, ginstate, attnum, itup,
												 &keys[nitems].category);
			keys[nitems].tid = itup->t_tid;
			keys[nitems].tids = NULL;
			keys[nitems].ntids = 0;
			nitems++;
		}

		blkno = GinPageGetOpaque(page)->rightlink;
		if (blkno == InvalidBlockNumber)
		{
			UnlockReleaseBuffer(buf);
			break;
		}
		if (gevel_visited_mark(visited, blkno))
			gevel_report_corruption(index, blkno, "a loop of links");

		/* Lock coupling keeps a concurrent cleanup from deleting the next page */
		nextbuf = gevel_read_lock_buffer(index, blkno, strategy);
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
	qsort_interruptible(keys, nitems, sizeof(GevelGinPendingKey), gevel_gin_pending_item_cmp, &cmparg);

	/* Collapse equal keys; each gets a slice of alltids */
	alltids = (ItemPointerData *) MemoryContextAllocHuge(CurrentMemoryContext,
														 sizeof(ItemPointerData) * nitems);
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
gevel_gin_stat_put(Tuplestorestate *tupstore, TupleDesc tupdesc,
				   Datum key, GinNullCategory category, int64 nrow)
{
	Datum		values[2];
	bool		nulls[2];

	values[0] = key;
	nulls[0] = (category != GIN_CAT_NORM_KEY);
	values[1] = Int32GetDatum((int32) Min(nrow, (int64) PG_INT32_MAX));
	nulls[1] = false;

	tuplestore_putvalues(tupstore, tupdesc, values, nulls);
}

static Datum
gevel_gin_stat(PG_FUNCTION_ARGS, bool textarg)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = textarg ? gevel_resolve_index_name(fcinfo)
									 : gevel_resolve_index_oid(fcinfo);
	int				attnum = (PG_NARGS() == 2) ? PG_GETARG_INT32(1) : 0;
	Relation		index = gevel_index_open(relOid, GIN_AM_OID);
	GinState		ginstate;
	Form_pg_attribute att;
	TupleDesc		tupdesc;
	Tuplestorestate *tupstore;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited_entry;
	MemoryContext	pendctx;
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	Page			p = (Page) pageCopy.data;
	BlockNumber		blkno;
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
	if (tupstore == NULL)
	{
		gevel_index_close(index);
		return (Datum) 0;
	}

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited_entry = gevel_visited_init(64);
	pendctx = AllocSetContextCreate(CurrentMemoryContext,
									"gin_stat_pending_list",
									ALLOCSET_DEFAULT_SIZES);
	target_attnum = (OffsetNumber) (attnum + 1);
	cmparg.ginstate = &ginstate;
	cmparg.attnum = target_attnum;

	oldcontext = MemoryContextSwitchTo(pendctx);
	pending = gevel_gin_collect_pending(index, &ginstate, target_attnum,
										strategy, &npending);
	MemoryContextSwitchTo(oldcontext);

	blkno = gevel_gin_find_first_leaf(index, &ginstate, target_attnum,
									  strategy, visited_entry, p);

	/* Scan entry leaf pages from the copied page without holding buffer locks */
	for (;;)
	{
		OffsetNumber	maxoff = PageGetMaxOffsetNumber(p);
		OffsetNumber	off;
		bool			done = GinPageRightMost(p);

		if (!GinPageIsDeleted(p))
		{
			for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
			{
				IndexTuple		itup = (IndexTuple) PageGetItem(p, PageGetItemId(p, off));
				OffsetNumber	tup_attnum;
				GinNullCategory category;
				Datum			key;
				int64			nrow;
				GevelGinPendingKey cur;
				const ItemPointerData *probe;
				int				nprobe;
				int				nmatched;

				CHECK_FOR_INTERRUPTS();

				tup_attnum = gevel_gin_get_attrnum(index, blkno, &ginstate, itup);

				if (tup_attnum < target_attnum)
					continue;
				if (tup_attnum > target_attnum)
				{
					done = true;
					break;
				}

				key = gevel_gin_get_key(index, blkno, &ginstate, target_attnum, itup, &category);
				cur.key = key;
				cur.category = category;

				/* Pending-only keys that sort before this entry */
				while (pi < npending &&
					   gevel_gin_pending_cmp(&pending[pi], &cur, &cmparg) < 0)
				{
					gevel_gin_stat_put(tupstore, tupdesc, pending[pi].key,
									   pending[pi].category, pending[pi].ntids);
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
														strategy, probe, nprobe, &nmatched);
				else if (probe != NULL)
				{
					int			nitems;
					int			probepos = 0;
					ItemPointer items;

					gevel_gin_posting_size(index, blkno, itup);
					items = ginReadTuple(&ginstate, target_attnum, itup, &nitems);
					nrow = nitems;
					nmatched = gevel_gin_count_tid_matches(items, nitems, probe, nprobe, &probepos);
					if (items != NULL)
						pfree(items);
				}
				else
					nrow = GinGetNPosting(itup);

				nrow += Max(nprobe - nmatched, 0);

				gevel_gin_stat_put(tupstore, tupdesc, key, category, nrow);
			}
		}

		if (done)
			break;
		blkno = GinPageGetOpaque(p)->rightlink;
		gevel_gin_read_entry_page(index, blkno, strategy, visited_entry, p);
	}

	for (; pi < npending; pi++)
		gevel_gin_stat_put(tupstore, tupdesc, pending[pi].key,
						   pending[pi].category, pending[pi].ntids);

	MemoryContextDelete(pendctx);
	gevel_visited_free(visited_entry);
	FreeAccessStrategy(strategy);
	gevel_index_close(index);
	return (Datum) 0;
}

PG_FUNCTION_INFO_V1(gin_stat);
Datum
gin_stat(PG_FUNCTION_ARGS)
{
	return gevel_gin_stat(fcinfo, false);
}

PG_FUNCTION_INFO_V1(gin_stat_text);
Datum
gin_stat_text(PG_FUNCTION_ARGS)
{
	return gevel_gin_stat(fcinfo, true);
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
gevel_gin_compute_statpage(Relation index, GinPageStat *st)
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

		if (!PageIsNew(page))
			gevel_check_page(index, blkno, page, sizeof(GinPageOpaqueData));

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
				nlist = gevel_gin_data_leaf_count_items(index, blkno, page);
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

			gevel_check_items(index, blkno, page);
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
				IndexTuple	itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, i));
				Size		dataOff = IndexInfoFindDataOffset(itup->t_info);

				if (is_leaf)
				{
					st->entryLeafTuplesCount++;
					if (GinIsPostingTree(itup))
						st->entryAttrSize += IndexTupleSize(itup) - dataOff;
					else
					{
						st->entryPostingCount += GinGetNPosting(itup);
						st->entryPostingSize += gevel_gin_posting_size(index, blkno, itup);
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

	gevel_gin_compute_statpage(index, &st);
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
gevel_gin_emit_statpage_record(ReturnSetInfo *rsinfo,
							   Relation heapRel pg_attribute_unused(),
							   Relation index, Oid idxOid)
{
	GinPageStat st;
	Datum		values[22];
	bool		nulls[22];

	gevel_gin_compute_statpage(index, &st);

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
									gevel_gin_emit_statpage_record);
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
	int64			exact_pages = 0;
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
				exact_pages++;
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
			{
				exact_tuples += tbmres->ntuples;
				exact_pages++;
			}
		}
		tbm_end_iterate(iter);
	}
#endif
	/*
	 * index_getbitmap() counts a row twice while it is both in the pending list
	 * and in the tree, but the bitmap has it once.  Where the bitmap only has
	 * the page, assume as many rows as on the other pages.
	 */
	if (lossy_pages == 0)
		count = exact_tuples;
	else
		count = Max(count, exact_tuples +
					(int64) ((double) lossy_pages * exact_tuples / Max(exact_pages, 1)));

	tbm_free(bitmap);

	index_endscan(scan);
	gevel_index_close(index);
	table_close(heapRel, AccessShareLock);

	PG_RETURN_INT64(count);
}
