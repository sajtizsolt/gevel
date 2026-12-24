#include "postgres.h"

#include "access/gin_private.h"
#include "access/table.h"
#include "catalog/pg_am.h"
#include "catalog/pg_type.h"
#include "commands/tablespace.h"
#include "lib/binaryheap.h"
#include "miscadmin.h"
#include "nodes/tidbitmap.h"
#include "tsearch/ts_utils.h"
#include "utils/fmgroids.h"
#include "utils/guc.h"
#include "utils/logtape.h"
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

	/* The format before 9.4: an item count and an array of TIDs */
	if (GinPageGetOpaque(page)->maxoff > GinDataPageMaxDataSize / sizeof(ItemPointerData))
		gevel_report_corruption(index, blkno, "corrupted page");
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
typedef struct GevelGinPendingItem
{
	IndexTuple	itup;			/* a copy, with the heap TID in t_tid */
	Datum		key;			/* points into itup */
	GinNullCategory category;
} GevelGinPendingItem;

/* Sorted items: on tape, or the last ones in pending->items if tape is NULL */
typedef struct GevelGinPendingRun
{
	LogicalTape *tape;
	GevelGinPendingItem next;
} GevelGinPendingRun;

typedef struct GevelGinPending
{
	GinState   *ginstate;
	OffsetNumber attnum;

	GevelGinPendingItem *items;
	int			nitems;
	int			maxitems;
	int			nread;
	Size		memused;

	LogicalTapeSet *tapeset;
	List	   *runs;
	binaryheap *heap;			/* of the runs, by their next item */

	/* The current key with its sorted, distinct heap TIDs; ntids is 0 at the end */
	GevelGinPendingItem cur;
	ItemPointerData *tids;
	int			ntids;
	int			maxtids;
} GevelGinPending;

static int
gevel_gin_pending_cmp_key(GevelGinPending *pending, const GevelGinPendingItem *item,
						  Datum key, GinNullCategory category)
{
	return ginCompareEntries(pending->ginstate, pending->attnum,
							 item->key, item->category, key, category);
}

/* Order by key, then heap TID */
static int
gevel_gin_pending_cmp_item(const void *a, const void *b, void *arg)
{
	const GevelGinPendingItem *ia = (const GevelGinPendingItem *) a;
	const GevelGinPendingItem *ib = (const GevelGinPendingItem *) b;
	int			res = gevel_gin_pending_cmp_key((GevelGinPending *) arg, ia, ib->key, ib->category);

	return res != 0 ? res : ItemPointerCompare(&ia->itup->t_tid, &ib->itup->t_tid);
}

/* Reversed, because binaryheap keeps the largest first */
static int
gevel_gin_pending_cmp_run(Datum a, Datum b, void *arg)
{
	return gevel_gin_pending_cmp_item(&((GevelGinPendingRun *) DatumGetPointer(b))->next,
									  &((GevelGinPendingRun *) DatumGetPointer(a))->next, arg);
}

static void
gevel_gin_pending_add(GevelGinPending *pending, IndexTuple itup)
{
	GevelGinPendingItem *item;

	if (pending->nitems == pending->maxitems)
	{
		pending->maxitems *= 2;
		pending->items = (GevelGinPendingItem *)
			repalloc_huge(pending->items, pending->maxitems * sizeof(GevelGinPendingItem));
	}
	item = &pending->items[pending->nitems++];
	item->itup = itup;
	item->key = gintuple_get_key(pending->ginstate, itup, &item->category);
	pending->memused += GetMemoryChunkSpace(itup) + sizeof(GevelGinPendingItem);
}

/* The next tuple on tape, or NULL at the end */
static IndexTuple
gevel_gin_read_tape(LogicalTape *tape)
{
	IndexTupleData head;
	IndexTuple	itup;
	size_t		len = LogicalTapeRead(tape, &head, sizeof(head));

	CHECK_FOR_INTERRUPTS();
	if (len == 0)
		return NULL;
	itup = (IndexTuple) palloc(IndexTupleSize(&head));
	*itup = head;
	len += LogicalTapeRead(tape, itup + 1, IndexTupleSize(&head) - sizeof(head));
	if (len != IndexTupleSize(&head))
		elog(ERROR, "unexpected end of tape");
	return itup;
}

/* Sort the items in memory and make them a run */
static void
gevel_gin_pending_end_run(GevelGinPending *pending, bool to_tape)
{
	GevelGinPendingRun *run = (GevelGinPendingRun *) palloc0(sizeof(GevelGinPendingRun));
	int			i;

	qsort_interruptible(pending->items, pending->nitems, sizeof(GevelGinPendingItem),
						gevel_gin_pending_cmp_item, pending);
	pending->runs = lappend(pending->runs, run);
	if (!to_tape)
		return;

	run->tape = LogicalTapeCreate(pending->tapeset);
	for (i = 0; i < pending->nitems; i++)
	{
		LogicalTapeWrite(run->tape, pending->items[i].itup, IndexTupleSize(pending->items[i].itup));
		pfree(pending->items[i].itup);
	}
	LogicalTapeRewindForRead(run->tape, BLCKSZ);
	pending->nitems = 0;
	pending->memused = 0;
}

/* Load the next item of a run; false at its end */
static bool
gevel_gin_pending_advance_run(GevelGinPending *pending, GevelGinPendingRun *run)
{
	if (run->tape == NULL)
	{
		if (pending->nread == pending->nitems)
			return false;
		run->next = pending->items[pending->nread++];
		return true;
	}
	run->next.itup = gevel_gin_read_tape(run->tape);
	if (run->next.itup == NULL)
		return false;
	run->next.key = gintuple_get_key(pending->ginstate, run->next.itup, &run->next.category);
	return true;
}

/* Go to the next key and collect its heap TIDs from all runs */
static void
gevel_gin_pending_next(GevelGinPending *pending)
{
	pending->ntids = 0;
	while (!binaryheap_empty(pending->heap))
	{
		GevelGinPendingRun *run = (GevelGinPendingRun *)
			DatumGetPointer(binaryheap_first(pending->heap));
		GevelGinPendingItem item = run->next;

		CHECK_FOR_INTERRUPTS();

		if (pending->ntids > 0 &&
			gevel_gin_pending_cmp_key(pending, &pending->cur, item.key, item.category) != 0)
			break;

		if (pending->ntids == pending->maxtids)
		{
			pending->maxtids *= 2;
			pending->tids = (ItemPointerData *)
				repalloc_huge(pending->tids, pending->maxtids * sizeof(ItemPointerData));
		}
		if (pending->ntids == 0)
		{
			if (pending->cur.itup != NULL)
				pfree(pending->cur.itup);
			pending->cur = item;
			pending->tids[pending->ntids++] = item.itup->t_tid;
		}
		else
		{
			if (!ItemPointerEquals(&pending->tids[pending->ntids - 1], &item.itup->t_tid))
				pending->tids[pending->ntids++] = item.itup->t_tid;
			pfree(item.itup);
		}

		if (gevel_gin_pending_advance_run(pending, run))
			binaryheap_replace_first(pending->heap, PointerGetDatum(run));
		else
			(void) binaryheap_remove_first(pending->heap);
	}
}

/*
 * Collect the pending-list tuples of column attnum, for going through their
 * keys in entry-tree order with gevel_gin_pending_next().  What doesn't fit in
 * work_mem is sorted in parts on temporary tapes, which are then merged.
 */
static void
gevel_gin_pending_begin(GevelGinPending *pending, Relation index, GinState *ginstate,
						OffsetNumber attnum, BufferAccessStrategy strategy)
{
	Size		maxmem = work_mem * (Size) 1024;
	LogicalTape *unsorted = NULL;
	Buffer		metabuf;
	Buffer		buf;
	BlockNumber blkno;
	gevel_visited_hash *visited;
	ListCell   *lc;

	memset(pending, 0, sizeof(GevelGinPending));
	pending->ginstate = ginstate;
	pending->attnum = attnum;
	pending->maxitems = 64;
	pending->items = (GevelGinPendingItem *) palloc(pending->maxitems * sizeof(GevelGinPendingItem));
	pending->maxtids = 64;
	pending->tids = (ItemPointerData *) palloc(pending->maxtids * sizeof(ItemPointerData));
	PrepareTempTablespaces();

	metabuf = gevel_read_lock_buffer(index, GIN_METAPAGE_BLKNO, strategy);
	blkno = GinPageGetMeta(BufferGetPage(metabuf))->head;
	if (blkno == GIN_METAPAGE_BLKNO)
		gevel_report_corruption(index, GIN_METAPAGE_BLKNO, "corrupted page");

	visited = gevel_visited_init(16);
	buf = metabuf;
	while (blkno != InvalidBlockNumber)
	{
		Buffer		nextbuf;
		Page		page;
		OffsetNumber maxoff;
		OffsetNumber off;

		if (gevel_visited_mark(visited, blkno))
			gevel_report_corruption(index, blkno, "a loop of links");

		/* Lock coupling keeps a concurrent cleanup from deleting the next page */
		nextbuf = gevel_read_lock_buffer(index, blkno, strategy);
		UnlockReleaseBuffer(buf);
		buf = nextbuf;

		page = BufferGetPage(buf);
		gevel_check_page(index, blkno, page, sizeof(GinPageOpaqueData));
		if (!GinPageIsList(page))
			gevel_report_corruption(index, blkno, "corrupted pending list");
		gevel_check_items(index, blkno, page);

		maxoff = PageGetMaxOffsetNumber(page);
		for (off = FirstOffsetNumber; off <= maxoff; off = OffsetNumberNext(off))
		{
			IndexTuple	itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, off));
			GinNullCategory category;

			if (gevel_gin_get_attrnum(index, blkno, ginstate, itup) != attnum)
				continue;
			(void) gevel_gin_get_key(index, blkno, ginstate, attnum, itup, &category);

			if (pending->memused < maxmem)
			{
				gevel_gin_pending_add(pending, CopyIndexTuple(itup));
				continue;
			}
			/* Don't sort now, that would keep the page locked for long */
			if (unsorted == NULL)
			{
				pending->tapeset = LogicalTapeSetCreate(false, NULL, -1);
				unsorted = LogicalTapeCreate(pending->tapeset);
			}
			LogicalTapeWrite(unsorted, itup, IndexTupleSize(itup));
		}
		blkno = GinPageGetOpaque(page)->rightlink;
	}
	UnlockReleaseBuffer(buf);
	gevel_visited_free(visited);

	if (unsorted != NULL)
	{
		IndexTuple	itup;

		LogicalTapeRewindForRead(unsorted, BLCKSZ);
		while ((itup = gevel_gin_read_tape(unsorted)) != NULL)
		{
			if (pending->memused >= maxmem)
				gevel_gin_pending_end_run(pending, true);
			gevel_gin_pending_add(pending, itup);
		}
		LogicalTapeClose(unsorted);
	}
	if (pending->nitems > 0)
		gevel_gin_pending_end_run(pending, false);

	pending->heap = binaryheap_allocate(list_length(pending->runs) + 1,
										gevel_gin_pending_cmp_run, pending);
	foreach(lc, pending->runs)
	{
		(void) gevel_gin_pending_advance_run(pending, (GevelGinPendingRun *) lfirst(lc));
		binaryheap_add_unordered(pending->heap, PointerGetDatum(lfirst(lc)));
	}
	binaryheap_build(pending->heap);
	gevel_gin_pending_next(pending);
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
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	Page			p = (Page) pageCopy.data;
	BlockNumber		blkno;
	OffsetNumber	target_attnum;
	GevelGinPending	pending;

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
	target_attnum = (OffsetNumber) (attnum + 1);
	gevel_gin_pending_begin(&pending, index, &ginstate, target_attnum, strategy);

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
				int				cmp = 1;
				const ItemPointerData *probe;
				int				nmatched = 0;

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

				/* Pending-only keys that sort before this entry */
				while (pending.ntids > 0 &&
					   (cmp = gevel_gin_pending_cmp_key(&pending, &pending.cur, key, category)) < 0)
				{
					gevel_gin_stat_put(tupstore, tupdesc, pending.cur.key,
									   pending.cur.category, pending.ntids);
					gevel_gin_pending_next(&pending);
				}
				probe = (pending.ntids > 0 && cmp == 0) ? pending.tids : NULL;

				if (GinIsPostingTree(itup))
					nrow = gevel_gin_count_posting_tree(index, GinGetPostingTree(itup),
														strategy, probe, pending.ntids, &nmatched);
				else if (probe != NULL)
				{
					int			nitems;
					int			probepos = 0;
					ItemPointer items;

					gevel_gin_posting_size(index, blkno, itup);
					items = ginReadTuple(&ginstate, target_attnum, itup, &nitems);
					nrow = nitems;
					nmatched = gevel_gin_count_tid_matches(items, nitems, probe,
														   pending.ntids, &probepos);
					if (items != NULL)
						pfree(items);
				}
				else
					nrow = GinGetNPosting(itup);

				if (probe != NULL)
				{
					nrow += pending.ntids - nmatched;
					gevel_gin_pending_next(&pending);
				}

				gevel_gin_stat_put(tupstore, tupdesc, key, category, nrow);
			}
		}

		if (done)
			break;
		blkno = GinPageGetOpaque(p)->rightlink;
		gevel_gin_read_entry_page(index, blkno, strategy, visited_entry, p);
	}

	for (; pending.ntids > 0; gevel_gin_pending_next(&pending))
		gevel_gin_stat_put(tupstore, tupdesc, pending.cur.key,
						   pending.cur.category, pending.ntids);

	if (pending.tapeset != NULL)
		LogicalTapeSetClose(pending.tapeset);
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
	BufferAccessStrategy strategy;
	GevelPageMap map;
	PGAlignedBlock metapage;

	memset(st, 0, sizeof(GinPageStat));

	gevel_page_map_begin(&map, index, sizeof(GinPageOpaqueData), (Page) metapage.data);
	gevel_page_map_link(&map, GIN_METAPAGE_BLKNO, GIN_ROOT_BLKNO);
	blkno = GinPageGetMeta((Page) metapage.data)->head;
	if (blkno != InvalidBlockNumber)
		gevel_page_map_link(&map, GIN_METAPAGE_BLKNO, blkno);
	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = GIN_ROOT_BLKNO; blkno < map.npages; blkno++)
	{
		Buffer		buffer;
		Page		page;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_lock_buffer(index, blkno, strategy);
		page = BufferGetPage(buffer);

		if (!PageIsNew(page))
		{
			gevel_check_page(index, blkno, page, sizeof(GinPageOpaqueData));
			if (!GinPageIsDeleted(page) && !GinPageRightMost(page))
				gevel_page_map_link(&map, blkno, GinPageGetOpaque(page)->rightlink);
		}

		if (PageIsNew(page))
		{
			map.flags[blkno] |= GEVEL_PAGE_ZERO;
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
				OffsetNumber i,
							 maxoff = GinPageGetOpaque(page)->maxoff;

				if (maxoff > GinDataPageMaxDataSize / sizeof(PostingItem))
					gevel_report_corruption(index, blkno, "corrupted page");
				st->dataInnerPages++;
				st->dataInnerFreeSpace += GinNonLeafDataPageGetFreeSpace(page);
				st->dataInnerTuplesCount += maxoff;
				for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
					gevel_page_map_link(&map, blkno,
										PostingItemGetBlockNumber(GinDataPageGetPostingItem(page, i)));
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

				/* A downlink or the root of a posting tree */
				if (!is_leaf || GinIsPostingTree(itup))
					gevel_page_map_link(&map, blkno, GinItemPointerGetBlockNumber(&itup->t_tid));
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
	gevel_page_map_end(&map);
	st->totalPages = map.npages - 1;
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

/* TS_execute() callback for a row that has none of the plain words in the query */
static TSTernaryValue
gevel_tsquery_no_plain_words(void *arg pg_attribute_unused(), QueryOperand *val,
							 ExecPhraseData *data pg_attribute_unused())
{
	return val->prefix ? TS_YES : TS_NO;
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
	int				guc_nestlevel;
	char			mem[12];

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

	/*
	 * The count is only exact while the matching rows fit in the bitmaps here
	 * and in the scan, so allow them the memory for maintenance work.
	 */
	guc_nestlevel = NewGUCNestLevel();
	snprintf(mem, sizeof(mem), "%d", Max(work_mem, maintenance_work_mem));
	(void) set_config_option("work_mem", mem, PGC_USERSET, PGC_S_SESSION,
							 GUC_ACTION_SAVE, true, 0, false);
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
	 * and in the tree, but the bitmap has it once.  Without the help of a plain
	 * word, prefix searches and negations can give a whole page, which counts
	 * as one row: assume as many as on the other pages.
	 */
	if (lossy_pages == 0)
		count = exact_tuples;
	else if (TS_execute(GETQUERY(PG_GETARG_TSQUERY(1)), NULL, TS_EXEC_PHRASE_NO_POS,
						gevel_tsquery_no_plain_words))
		count = Max(count, exact_tuples +
					(int64) ((double) lossy_pages * exact_tuples / Max(exact_pages, 1)));

	tbm_free(bitmap);
	AtEOXact_GUC(true, guc_nestlevel);

	index_endscan(scan);
	gevel_index_close(index);
	table_close(heapRel, AccessShareLock);

	PG_RETURN_INT64(count);
}
