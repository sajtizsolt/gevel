#include "postgres.h"

#ifndef WIN32
#include <sys/socket.h>			/* AF_INET, used by utils/inet.h */
#endif

#include "access/gist_private.h"
#include "catalog/pg_am.h"
#include "miscadmin.h"
#include "utils/fmgroids.h"
#include "utils/inet.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "gevel.h"

#define GIST_USABLE_PAGESIZE  (BLCKSZ - SizeOfPageHeaderData - MAXALIGN(sizeof(GISTPageOpaqueData)))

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

static inline void
gevel_gist_stack_init(GevelBlockStack *s, int initial_cap)
{
	s->len = 0;
	s->cap = initial_cap;
	s->elems = (GevelBlockStackElem *) palloc(sizeof(GevelBlockStackElem) * initial_cap);
}

static inline void
gevel_gist_stack_free(GevelBlockStack *s)
{
	pfree(s->elems);
}

static inline void
gevel_gist_stack_push(GevelBlockStack *s, BlockNumber blk, int level,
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
gevel_gist_stack_push_unvisited(GevelBlockStack *s, gevel_visited_hash *visited,
								Relation rel, BlockNumber *totalBlocks,
								BlockNumber blk, int level,
								OffsetNumber coff, XLogRecPtr parent_lsn)
{
	if (gevel_blkno_in_range(rel, blk, totalBlocks) &&
		!gevel_visited_mark(visited, blk))
		gevel_gist_stack_push(s, blk, level, coff, parent_lsn);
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

/* Called for every live page reached, with a private copy of the page */
typedef void (*GevelGistVisitFn) (void *arg, BlockNumber blk, int level,
								  OffsetNumber coff, Page page);

/*
 * GiST walk shared by gist_stat(_record), gist_tree and gist_print.  coff is
 * the offset of the page's downlink in its parent; maxdepth -1 means no depth
 * limit.
 */
static void
gevel_gist_traverse(Relation index, int root_level, int maxdepth,
					GevelGistVisitFn visit, void *arg)
{
	BlockNumber			 totalBlocks = RelationGetNumberOfBlocks(index);
	BufferAccessStrategy strategy;
	gevel_visited_hash	*visited;
	GevelBlockStack		 stack;
	PGAlignedBlock		 pageCopy;
	Page				 p = (Page) pageCopy.data;

	if (totalBlocks == 0)
		return;

	strategy = GetAccessStrategy(BAS_BULKREAD);
	visited = gevel_visited_init(Min(totalBlocks, 1024));
	gevel_gist_stack_init(&stack, 64);
	gevel_gist_stack_push_unvisited(&stack, visited, index, &totalBlocks,
									GIST_ROOT_BLKNO, root_level, 0, InvalidXLogRecPtr);

	while (stack.len > 0)
	{
		GevelBlockStackElem cur = stack.elems[--stack.len];
		Buffer				buffer;

		CHECK_FOR_INTERRUPTS();

		buffer = gevel_read_lock_buffer(index, cur.blk, strategy);
		memcpy(p, BufferGetPage(buffer), BLCKSZ);
		UnlockReleaseBuffer(buffer);

		if (PageIsNew(p) || GistPageIsDeleted(p))
			continue;

		visit(arg, cur.blk, cur.level, cur.coff, p);

		/* Push rightlink first, then children in reverse for left-to-right DFS */
		if (gevel_gist_should_follow_right(cur.blk, p, cur.parent_lsn))
			gevel_gist_stack_push_unvisited(&stack, visited, index, &totalBlocks,
											GistPageGetOpaque(p)->rightlink, cur.level,
											cur.coff, cur.parent_lsn);

		if (!GistPageIsLeaf(p) && (maxdepth < 0 || cur.level - root_level < maxdepth))
		{
			OffsetNumber off;

			for (off = PageGetMaxOffsetNumber(p); off >= FirstOffsetNumber; off = OffsetNumberPrev(off))
			{
				ItemId		iid = PageGetItemId(p, off);
				IndexTuple	itup;

				if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
					continue;

				/* GistTupleIsInvalid only invalidates the union key, not the downlink */
				itup = (IndexTuple) PageGetItem(p, iid);
				gevel_gist_stack_push_unvisited(&stack, visited, index, &totalBlocks,
												ItemPointerGetBlockNumber(&itup->t_tid),
												cur.level + 1, off, PageGetLSN(p));
			}
		}
	}

	gevel_gist_stack_free(&stack);
	gevel_visited_free(visited);
	FreeAccessStrategy(strategy);
}

typedef struct GevelGistWalkState
{
	IdxStat    *stat;
	StringInfo	tree;
} GevelGistWalkState;

static void
gevel_gist_walk_visit(void *arg, BlockNumber blk, int level, OffsetNumber coff, Page page)
{
	GevelGistWalkState *state = (GevelGistWalkState *) arg;
	IdxStat    *stat_out = state->stat;
	OffsetNumber maxoff = PageGetMaxOffsetNumber(page);
	OffsetNumber i;
	int			exactFree = (int) PageGetExactFreeSpace(page);
	int			used = ((int) GIST_USABLE_PAGESIZE > exactFree)
		? ((int) GIST_USABLE_PAGESIZE - exactFree)
		: 0;
	bool		isLeaf = GistPageIsLeaf(page);
	int			validTuples = 0;

	if (stat_out != NULL)
	{
		stat_out->numpages++;
		stat_out->tuplesize += used;
		stat_out->totalsize += BLCKSZ;
		if (stat_out->level < level)
			stat_out->level = level;
		if (isLeaf)
		{
			stat_out->numleafpages++;
			stat_out->leaftuplesize += used;
		}
	}

	for (i = FirstOffsetNumber; i <= maxoff; i = OffsetNumberNext(i))
	{
		ItemId		iid = PageGetItemId(page, i);

		if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
			continue;

		validTuples++;
		if (stat_out != NULL)
		{
			stat_out->numtuple++;
			if (isLeaf)
			{
				stat_out->numleaftuple++;
				if (ItemIdIsDead(iid))
					stat_out->numinvalidtuple++;
			}
			else if (GistTupleIsInvalid((IndexTuple) PageGetItem(page, iid)))
				stat_out->numinvalidtuple++;
		}
	}

	if (state->tree != NULL)
	{
		BlockNumber rightlink = GistPageGetOpaque(page)->rightlink;

		appendStringInfoSpaces(state->tree, level * 4);
		appendStringInfo(state->tree,
						 "%d(l:%d) blk: %u numTuple: %d free: %db(%.2f%%) rightlink:%u (%s)\n",
						 coff, level, blk, validTuples, (int) PageGetFreeSpace(page),
						 100.0 * ((float) used) / ((float) GIST_USABLE_PAGESIZE),
						 rightlink,
						 (rightlink == InvalidBlockNumber) ? "InvalidBlockNumber" : "OK");
	}
}

/*
 * Statistics collection (stat_out != NULL) and tree structure dump
 * (tree_out != NULL).  The root is level 0.
 */
static void
gevel_gist_walk(Relation index, int maxlevel, IdxStat *stat_out, StringInfo tree_out)
{
	GevelGistWalkState state;

	if (stat_out != NULL)
		memset(stat_out, 0, sizeof(IdxStat));

	state.stat = stat_out;
	state.tree = tree_out;
	gevel_gist_traverse(index, 0, maxlevel, gevel_gist_walk_visit, &state);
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
gevel_gist_emit_stat_record(ReturnSetInfo *rsinfo,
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
									gevel_gist_emit_stat_record);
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

typedef struct GevelGistPrintState
{
	GevelTreePrintCtx ctx;
	bool	   *inet_cols;
} GevelGistPrintState;

static void
gevel_gist_print_visit(void *arg, BlockNumber blk, int level,
					   OffsetNumber coff pg_attribute_unused(), Page p)
{
	GevelGistPrintState *state = (GevelGistPrintState *) arg;
	GevelTreePrintCtx *ctx = &state->ctx;
	OffsetNumber maxoff = PageGetMaxOffsetNumber(p);
	OffsetNumber off;
	bool		isLeaf = GistPageIsLeaf(p);
	int			key_natts = isLeaf
		? ctx->idx_natts
		: IndexRelationGetNumberOfKeyAttributes(ctx->index);
	int			i;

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

		MemoryContextReset(ctx->tmpctx);
		oldcontext = MemoryContextSwitchTo(ctx->tmpctx);

		ctx->dvalues[0] = Int32GetDatum(level);
		ctx->nulls[0] = false;
		ctx->dvalues[1] = BoolGetDatum(isValid);
		ctx->nulls[1] = false;

		gevel_extract_index_attrs(ctx->index, ctx->tupdesc, ituple, key_natts,
								  isInvalidKey, ctx->dvalues + 2, ctx->nulls + 2);

		for (i = 0; i < ctx->idx_natts; i++)
		{
			if (state->inet_cols[i] && !ctx->nulls[i + 2])
				ctx->dvalues[i + 2] = gevel_gist_inet_key_to_inet(ctx->dvalues[i + 2], isLeaf,
																  &ctx->nulls[i + 2]);
		}

		if (ctx->include_tids)
		{
			int base = ctx->idx_natts + 2;

			ItemPointerSet(&tup_tid, blk, off);
			target_tid = ituple->t_tid;

			ctx->dvalues[base] = PointerGetDatum(&tup_tid);
			ctx->nulls[base] = false;
			ctx->dvalues[base + 1] = PointerGetDatum(&target_tid);
			ctx->nulls[base + 1] = false;
		}

		MemoryContextSwitchTo(oldcontext);
		tuplestore_putvalues(ctx->tupstore, ctx->tupdesc, ctx->dvalues, ctx->nulls);
	}
}

static Datum
gevel_gist_print(PG_FUNCTION_ARGS, bool textarg)
{
	GevelGistPrintState state;
	int			i;

	if (!gevel_tree_print_begin(fcinfo, GIST_AM_OID, textarg, &state.ctx))
		return (Datum) 0;

	state.inet_cols = (bool *) palloc0(sizeof(bool) * state.ctx.idx_natts);
	for (i = 0; i < IndexRelationGetNumberOfKeyAttributes(state.ctx.index); i++)
		state.inet_cols[i] = index_getprocid(state.ctx.index, i + 1, GIST_COMPRESS_PROC) == F_INET_GIST_COMPRESS;

	/* gist_print numbers the root as level 1 */
	gevel_gist_traverse(state.ctx.index, 1, -1, gevel_gist_print_visit, &state);

	pfree(state.inet_cols);
	gevel_tree_print_end(&state.ctx);
	return (Datum) 0;
}

PG_FUNCTION_INFO_V1(gist_print);
Datum
gist_print(PG_FUNCTION_ARGS)
{
	return gevel_gist_print(fcinfo, false);
}

PG_FUNCTION_INFO_V1(gist_print_text);
Datum
gist_print_text(PG_FUNCTION_ARGS)
{
	return gevel_gist_print(fcinfo, true);
}
