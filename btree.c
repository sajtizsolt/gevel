#include "postgres.h"

#include "access/nbtree.h"
#include "catalog/pg_am.h"
#include "miscadmin.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "gevel.h"

#define BTREE_USABLE_PAGESIZE (BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(BTPageOpaqueData)))

static BlockNumber
gevel_btree_get_root_blkno(Relation index)
{
	Buffer		rootbuf = _bt_gettrueroot(index);
	BlockNumber rootBlk = P_NONE;

	if (BufferIsValid(rootbuf))
	{
		rootBlk = BufferGetBlockNumber(rootbuf);
		UnlockReleaseBuffer(rootbuf);
	}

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
 * also moves right through deleted and half-dead pages.  If those were the
 * parent's last child, this leads to a page beyond the bound, which is left
 * for its own parent.
 */
typedef struct GevelBtStackElem
{
	BlockNumber blk;
	int			level;
	IndexTuple	bound;
	bool		via_right;		/* not marked visited yet */
} GevelBtStackElem;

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
gevel_btree_pivot_identical(bool heapkeyspace, IndexTuple itup1, IndexTuple itup2)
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

/* The element takes ownership of bound */
static void
gevel_btree_stack_push(GevelBtStack *s, BlockNumber blk, int level,
					   IndexTuple bound, bool via_right)
{
	if (s->len == s->cap)
	{
		s->cap *= 2;
		s->elems = (GevelBtStackElem *) repalloc(s->elems,
												 sizeof(GevelBtStackElem) * s->cap);
	}
	s->elems[s->len].blk = blk;
	s->elems[s->len].level = level;
	s->elems[s->len].bound = bound;
	s->elems[s->len].via_right = via_right;
	s->len++;
}

/*
 * Where the key range of a page ends: <0 before bound, so that the walk must
 * move right, 0 at bound, >0 beyond it.
 */
static int
gevel_btree_compare_bound(Relation index, BlockNumber blkno, Page page,
						  BTPageOpaque opaque, IndexTuple bound, bool heapkeyspace)
{
	IndexTuple	hikey;
	Datum		values[INDEX_MAX_KEYS];
	bool		isnull[INDEX_MAX_KEYS];
	BTScanInsert key;
	int			cmp;

	if (P_RIGHTMOST(opaque))
		return bound == NULL ? 0 : 1;
	if (P_IGNORE(opaque) || bound == NULL || PageGetMaxOffsetNumber(page) < P_HIKEY)
		return -1;

	hikey = (IndexTuple) PageGetItem(page, PageGetItemId(page, P_HIKEY));
	if (gevel_btree_pivot_identical(heapkeyspace, hikey, bound))
		return 0;

	/* _bt_compare() must not see damaged tuples, see gevel_deform() */
	if (!_bt_check_natts(index, heapkeyspace, page, P_HIKEY))
		gevel_report_corruption(index, blkno, "corrupted tuple");
	gevel_deform_index_tuple(index, blkno, hikey, BTreeTupleGetNAtts(hikey, index), values, isnull);
	gevel_deform_index_tuple(index, blkno, bound, BTreeTupleGetNAtts(bound, index), values, isnull);
	key = _bt_mkscankey(index, bound);
	cmp = _bt_compare(index, key, page, P_HIKEY);
	pfree(key);
	/* With heap TIDs in the keys, 0 means that bound is truncated: it sorts before the high key */
	return (cmp > 0 || (cmp == 0 && !heapkeyspace)) ? -1 : 1;
}

/* Push the children of internal page "page", leftmost on top */
static void
gevel_btree_push_children(GevelBtStack *s, gevel_visited_hash *visited,
						  Page page, BTPageOpaque opaque, int child_level)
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
		IndexTuple	itup = (IndexTuple) PageGetItem(page, PageGetItemId(page, off));

		/* This pivot bounds the previous child */
		if (n > 0)
			bounds[n - 1] = CopyIndexTuple(itup);
		blks[n] = BTreeTupleGetDownLink(itup);
		bounds[n] = NULL;
		n++;
	}

	/* The last child is bounded by this page's high key */
	if (!P_RIGHTMOST(opaque))
		bounds[n - 1] = CopyIndexTuple((IndexTuple) PageGetItem(page, PageGetItemId(page, P_HIKEY)));

	for (k = n - 1; k >= 0; k--)
	{
		if (!gevel_visited_mark(visited, blks[k]))
			gevel_btree_stack_push(s, blks[k], child_level, bounds[k], false);
		else if (bounds[k] != NULL)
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
	BlockNumber rootBlk;
	bool		heapkeyspace;
	bool		allequalimage;
	BufferAccessStrategy strategy;
	gevel_visited_hash *visited;
	GevelBtStack stack;
	PGAlignedBlock pageCopy;
	Page		p = (Page) pageCopy.data;

	rootBlk = gevel_btree_get_root_blkno(index);
	if (rootBlk == P_NONE)
		return;

	_bt_metaversion(index, &heapkeyspace, &allequalimage);
	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(1024);
	stack.len = 0;
	stack.cap = 64;
	stack.elems = (GevelBtStackElem *) palloc(sizeof(GevelBtStackElem) * stack.cap);

	gevel_visited_mark(visited, rootBlk);
	gevel_btree_stack_push(&stack, rootBlk, root_level, NULL, false);

	while (stack.len > 0)
	{
		GevelBtStackElem cur = stack.elems[--stack.len];
		BTPageOpaque opaque;
		bool		ignore;
		int			cmp;

		CHECK_FOR_INTERRUPTS();

		gevel_read_page(index, cur.blk, sizeof(BTPageOpaqueData), strategy, p);
		opaque = (BTPageOpaque) PageGetSpecialPointer(p);
		if (P_ISMETA(opaque))
			gevel_report_corruption(index, cur.blk, "a misplaced metapage");
		ignore = P_IGNORE(opaque);
		if (!ignore)
			gevel_check_items(index, cur.blk, p);

		cmp = gevel_btree_compare_bound(index, cur.blk, p, opaque, cur.bound, heapkeyspace);
		if (cur.via_right && (cmp > 0 || gevel_visited_mark(visited, cur.blk)))
		{
			if (cur.bound != NULL)
				pfree(cur.bound);
			continue;
		}

		if (!ignore)
			visit(arg, cur.blk, cur.level, p);

		/* Right sibling first, so it is visited after this page's subtree */
		if (cmp < 0)
		{
			ereport(DEBUG1,
					(errmsg_internal("gevel: moving right from block %u to block %u of index \"%s\"",
									 cur.blk, opaque->btpo_next,
									 RelationGetRelationName(index))));
			gevel_btree_stack_push(&stack, opaque->btpo_next, cur.level, cur.bound, true);
		}
		else if (cur.bound != NULL)
			pfree(cur.bound);

		if (!ignore && !P_ISLEAF(opaque) &&
			(maxdepth < 0 || cur.level - root_level < maxdepth))
			gevel_btree_push_children(&stack, visited, p, opaque, cur.level + 1);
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
gevel_btree_emit_stat_record(ReturnSetInfo *rsinfo,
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
									gevel_btree_emit_stat_record);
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

		ituple = (IndexTuple) PageGetItem(p, iid);
		if (BTreeTupleIsPosting(ituple) &&
			(Size) BTreeTupleGetPostingOffset(ituple) +
			BTreeTupleGetNPosting(ituple) * sizeof(ItemPointerData) > IndexTupleSize(ituple))
			gevel_report_corruption(ctx->index, blk, "corrupted posting list");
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
		gevel_extract_index_attrs(ctx->index, ctx->tupdesc, blk, ituple, tup_natts,
								  ctx->dvalues + 2, ctx->nulls + 2);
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

static Datum
gevel_btree_print(PG_FUNCTION_ARGS, bool textarg)
{
	GevelTreePrintCtx ctx;

	if (!gevel_tree_print_begin(fcinfo, BTREE_AM_OID, textarg, &ctx))
		return (Datum) 0;

	/* btree_print numbers the root as level 1 */
	gevel_btree_traverse(ctx.index, 1, -1, gevel_btree_print_visit, &ctx);

	gevel_tree_print_end(&ctx);
	return (Datum) 0;
}

PG_FUNCTION_INFO_V1(btree_print);
Datum
btree_print(PG_FUNCTION_ARGS)
{
	return gevel_btree_print(fcinfo, false);
}

PG_FUNCTION_INFO_V1(btree_print_text);
Datum
btree_print_text(PG_FUNCTION_ARGS)
{
	return gevel_btree_print(fcinfo, true);
}
