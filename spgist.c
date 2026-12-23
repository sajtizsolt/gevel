#include "postgres.h"

#include "access/spgist_private.h"
#include "catalog/pg_am.h"
#include "catalog/pg_type.h"
#include "miscadmin.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#include "gevel.h"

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
gevel_spgist_slot_mark(gevel_sset_hash *set, BlockNumber blkno, OffsetNumber off, XLogRecPtr lsn)
{
	GevelSlotKey key;
	bool		found;

	key.slot = GEVEL_SPGIST_VISIT_KEY(blkno, off);
	key.lsn = lsn;
	gevel_sset_insert(set, key, &found);
	return found;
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
gevel_spgist_compute_stat(Relation index, SpGistPageStat *st)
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

	gevel_spgist_compute_stat(index, &st);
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
gevel_spgist_emit_stat_record(ReturnSetInfo *rsinfo,
							  Relation heapRel pg_attribute_unused(),
							  Relation index, Oid idxOid)
{
	SpGistPageStat	st;
	Datum			values[18];
	bool			nulls[18];

	gevel_spgist_compute_stat(index, &st);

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
									gevel_spgist_emit_stat_record);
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
gevel_spgist_resolve_type(Relation index, SpGistTypeDesc *typedesc)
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
gevel_spgist_stack_push(SpGistStack *s, Relation index,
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

static Datum
gevel_spgist_print(PG_FUNCTION_ARGS, bool textarg)
{
	ReturnSetInfo  *rsinfo = gevel_get_materialized_rsinfo(fcinfo);
	Oid				relOid = textarg ? gevel_resolve_index_name(fcinfo)
									 : gevel_resolve_index_oid(fcinfo);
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
	prefixType = gevel_spgist_resolve_type(index, &state.attPrefixType);
	labelType = gevel_spgist_resolve_type(index, &state.attLabelType);
	leafType = gevel_spgist_resolve_type(index, &state.attLeafType);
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
		gevel_spgist_stack_push(&stack, index, &totalBlocks, &ipd, 1);
	}
	ItemPointerSet(&ipd, SPGIST_ROOT_BLKNO, FirstOffsetNumber);
	gevel_spgist_stack_push(&stack, index, &totalBlocks, &ipd, 1);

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
						if (!gevel_spgist_slot_mark(visited, blkno, cur_off, PageGetLSN(p)))
							gevel_spgist_stack_push(&stack, index, &totalBlocks, &dt->pointer, level);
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

			if (gevel_spgist_slot_mark(visited, blkno, offset, PageGetLSN(p)))
				continue;

			iid = PageGetItemId(p, offset);
			if (!ItemIdIsValid(iid) || !ItemIdHasStorage(iid))
				continue;

			dt = (SpGistDeadTuple) PageGetItem(p, iid);
			if (dt->tupstate == SPGIST_REDIRECT)
			{
				gevel_spgist_stack_push(&stack, index, &totalBlocks, &dt->pointer, level);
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
				gevel_spgist_stack_push(&stack, index, &totalBlocks, &children[k], level + 1);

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

PG_FUNCTION_INFO_V1(spgist_print);
Datum
spgist_print(PG_FUNCTION_ARGS)
{
	return gevel_spgist_print(fcinfo, false);
}

PG_FUNCTION_INFO_V1(spgist_print_text);
Datum
spgist_print_text(PG_FUNCTION_ARGS)
{
	return gevel_spgist_print(fcinfo, true);
}
