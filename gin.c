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
gevel_gin_data_leaf_count_items(Page page)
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
gevel_gin_count_tid_matches(const ItemPointerData *a, int na,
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
					*nmatched += gevel_gin_count_tid_matches(items, nitems, probe, nprobe);
					if (items != NULL)
						pfree(items);
				}
				else
					totalRows += gevel_gin_data_leaf_count_items(dpage);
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
					nmatched = gevel_gin_count_tid_matches(items, nitems, probe, nprobe);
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
				nlist = gevel_gin_data_leaf_count_items(page);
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
