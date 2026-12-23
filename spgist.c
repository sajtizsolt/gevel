#include "postgres.h"

#include "access/spgist_private.h"
#include "catalog/pg_am.h"
#include "catalog/pg_type.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "utils/builtins.h"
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
	int64		nLeafDead;
} SpGistPageStat;

/* Check that node ends inside its inner tuple */
static inline void
gevel_spgist_check_node(Relation index, BlockNumber blkno, SpGistNodeTuple node, char *tupend)
{
	if ((char *) node + sizeof(IndexTupleData) > tupend ||
		(char *) node + IndexTupleSize(node) > tupend)
		gevel_report_corruption(index, blkno, "corrupted tuple");
}

static void
gevel_spgist_compute_stat(Relation index, SpGistPageStat *st)
{
	BlockNumber blkno;
	int			bufferSize = BLCKSZ - MAXALIGN(sizeof(SpGistPageOpaqueData)) - SizeOfPageHeaderData;
	BufferAccessStrategy strategy;
	GevelPageMap map;
	PGAlignedBlock metapage;

	memset(st, 0, sizeof(SpGistPageStat));

	gevel_page_map_begin(&map, index, sizeof(SpGistPageOpaqueData), (Page) metapage.data);
	gevel_page_map_link(&map, SPGIST_METAPAGE_BLKNO, SPGIST_ROOT_BLKNO);
	gevel_page_map_link(&map, SPGIST_METAPAGE_BLKNO, SPGIST_NULL_BLKNO);
	strategy = GetAccessStrategy(BAS_BULKREAD);

	for (blkno = SPGIST_ROOT_BLKNO; blkno < map.npages; blkno++)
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
			if (PageIsNew(page))
				map.flags[blkno] |= GEVEL_PAGE_ZERO;
			st->deletedPages++;
			UnlockReleaseBuffer(buffer);
			continue;
		}

		gevel_check_page(index, blkno, page, sizeof(SpGistPageOpaqueData));
		gevel_check_items(index, blkno, page);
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
			ItemId		iid = PageGetItemId(page, i);
			SpGistDeadTuple dt = (SpGistDeadTuple) PageGetItem(page, iid);

			if (dt->tupstate == SPGIST_DEAD)
				st->nLeafDead++;
			if (dt->tupstate != SPGIST_LIVE)
				continue;

			if (isLeaf)
				st->leafTuples++;
			else
			{
				SpGistInnerTuple innerTuple = (SpGistInnerTuple) dt;
				SpGistNodeTuple node;
				int			n;

				st->innerTuples++;
				if (innerTuple->allTheSame)
					st->nAllTheSame++;
				SGITITERATE(innerTuple, n, node)
				{
					gevel_spgist_check_node(index, blkno, node, (char *) dt + ItemIdGetLength(iid));
					if (ItemPointerIsValid(&node->t_tid))
						gevel_page_map_link(&map, blkno, ItemPointerGetBlockNumber(&node->t_tid));
				}
			}
		}

		UnlockReleaseBuffer(buffer);
	}

	FreeAccessStrategy(strategy);
	gevel_page_map_end(&map);

	st->totalPages = map.npages - 1;	/* discount metapage */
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
			 "innerRedirects:     " INT64_FORMAT "\n"
			 "leafDeadTuples:     " INT64_FORMAT,
			 st.totalPages, st.deletedPages, st.innerPages, st.leafPages, st.emptyPages,
			 (double) st.usedSpace / 1024.0,
			 (double) st.usedInnerSpace / 1024.0,
			 (double) st.usedLeafSpace / 1024.0,
			 (double) st.freeSpace / 1024.0,
			 st.fillRatio,
			 st.leafTuples, st.innerTuples, st.nAllTheSame,
			 st.nLeafPlaceholder, st.nInnerPlaceholder,
			 st.nLeafRedirect, st.nInnerRedirect, st.nLeafDead);

	PG_RETURN_TEXT_P(gevel_stringinfo_to_text(&out));
}

static void
gevel_spgist_emit_stat_record(ReturnSetInfo *rsinfo,
							  Relation heapRel pg_attribute_unused(),
							  Relation index, Oid idxOid)
{
	SpGistPageStat	st;
	Datum			values[19];
	bool			nulls[19];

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
	values[18] = Int64GetDatum(st.nLeafDead);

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

/*
 * A radix tree splits text between any two bytes, so a prefix or leaf value
 * can start or end inside a multibyte character.  Such bytes are not valid
 * text: show them as \xHH.
 */
static Datum
gevel_spgist_valid_text(Datum value)
{
	text	   *t = DatumGetTextPP(value);
	const char *s = VARDATA_ANY(t);
	int			len = VARSIZE_ANY_EXHDR(t);
	int			encoding = GetDatabaseEncoding();
	StringInfoData buf;

	if (pg_verify_mbstr(encoding, s, len, true))
		return value;

	initStringInfo(&buf);
	while (len > 0)
	{
		int			l = pg_encoding_verifymbchar(encoding, s, len);

		if (l > 0)
			appendBinaryStringInfo(&buf, s, l);
		else
		{
			appendStringInfo(&buf, "\\x%02x", (unsigned char) *s);
			l = 1;
		}
		s += l;
		len -= l;
	}
	return PointerGetDatum(cstring_to_text_with_len(buf.data, buf.len));
}

static inline void
gevel_spgist_stack_push(SpGistStack *s, ItemPointer ip, int level)
{
	if (!ItemPointerIsValid(ip))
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
	GevelSavedUser	saved;
	gevel_sset_hash *visited;
	SpGistStack		stack;
	bool			chain_seen[MaxOffsetNumber + 1];
	Datum		   *dvalues;
	bool		   *nulls;
	MemoryContext	tmpctx;
	MemoryContext	oldcontext;
	PGAlignedBlock	pageCopy;
	Page			p = (Page) pageCopy.data;
	ItemPointerData ipd;
	int				k;

	gevel_switch_to_owner(index, &saved);
	initSpGistState(&state, index);
	prefixType = gevel_spgist_resolve_type(index, &state.attPrefixType);
	labelType = gevel_spgist_resolve_type(index, &state.attLabelType);
	leafType = gevel_spgist_resolve_type(index, &state.attLeafType);
	gevel_restore_user(&saved);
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
	if (tupstore == NULL)
	{
		gevel_index_close(index);
		return (Datum) 0;
	}

	visited = gevel_sset_create(CurrentMemoryContext, 64, NULL);
	tmpctx = AllocSetContextCreate(CurrentMemoryContext,
								   "spgist_print_per_tuple",
								   ALLOCSET_DEFAULT_SIZES);
	stack.len = 0;
	stack.cap = 64;
	stack.elems = (SpGistStackElem *) palloc(sizeof(SpGistStackElem) * stack.cap);
	dvalues = (Datum *) palloc0(natts * sizeof(Datum));
	nulls = (bool *) palloc(natts * sizeof(bool));

	ItemPointerSet(&ipd, SPGIST_NULL_BLKNO, FirstOffsetNumber);
	gevel_spgist_stack_push(&stack, &ipd, 1);
	ItemPointerSet(&ipd, SPGIST_ROOT_BLKNO, FirstOffsetNumber);
	gevel_spgist_stack_push(&stack, &ipd, 1);

	while (stack.len > 0)
	{
		SpGistStackElem cur = stack.elems[--stack.len];
		ItemPointerData cur_iptr = cur.iptr;
		int				level = cur.level;
		BlockNumber		blkno = ItemPointerGetBlockNumber(&cur_iptr);
		OffsetNumber	offset = ItemPointerGetOffsetNumber(&cur_iptr);
		OffsetNumber	maxoff;

		CHECK_FOR_INTERRUPTS();

		/* No ring buffer: the walk comes back to a page for each tuple or chain on it */
		gevel_read_page(index, blkno, sizeof(SpGistPageOpaqueData), NULL, p);
		gevel_check_items(index, blkno, p);
		maxoff = PageGetMaxOffsetNumber(p);
		if (offset > maxoff && !(SpGistBlockIsRoot(blkno) && SpGistPageIsLeaf(p)))
			gevel_report_corruption(index, blkno, "no tuple for a link");

		if (SpGistPageIsLeaf(p))
		{
			bool			is_root_leaf = SpGistBlockIsRoot(blkno);
			OffsetNumber	cur_off = offset;

			/* Leaf chains stay on one page: a per-page bitmap stops loops */
			memset(chain_seen, false, sizeof(bool) * (maxoff + 1));

			while (cur_off >= FirstOffsetNumber && cur_off <= maxoff &&
				   !chain_seen[cur_off])
			{
				ItemId			iid = PageGetItemId(p, cur_off);
				SpGistDeadTuple dt = (SpGistDeadTuple) PageGetItem(p, iid);
				OffsetNumber	next_off = InvalidOffsetNumber;

				chain_seen[cur_off] = true;

				if (dt->tupstate == SPGIST_REDIRECT)
				{
					if (!gevel_spgist_slot_mark(visited, blkno, cur_off, PageGetLSN(p)))
						gevel_spgist_stack_push(&stack, &dt->pointer, level);
				}
				else if (dt->tupstate == SPGIST_LIVE)
				{
					SpGistLeafTuple leafTuple = (SpGistLeafTuple) dt;
					ItemPointerData tup_tid;
					MemoryContext	tupctx;

					MemoryContextReset(tmpctx);
					tupctx = MemoryContextSwitchTo(tmpctx);

					memset(nulls, true, natts * sizeof(bool));
					ItemPointerSet(&tup_tid, blkno, cur_off);
					dvalues[0] = PointerGetDatum(&tup_tid);
					nulls[0] = false;
					dvalues[3] = Int32GetDatum(level);
					nulls[3] = false;

					/* The key and any included columns; a NULL key alone is not stored */
					if (!(idx_natts == 1 && SpGistPageStoresNulls(p)) &&
						!gevel_deform(state.leafTupDesc, idx_natts, SGLTDATAPTR(leafTuple),
									  (char *) dt + ItemIdGetLength(iid),
									  SGLT_GET_HASNULLMASK(leafTuple)
									  ? (uint8 *) dt + sizeof(SpGistLeafTupleData) : NULL,
									  dvalues + 7, nulls + 7))
						gevel_report_corruption(index, blkno, "corrupted tuple");
					if (leafType == TEXTOID && !nulls[7])
						dvalues[7] = gevel_spgist_valid_text(dvalues[7]);

					MemoryContextSwitchTo(tupctx);
					tuplestore_putvalues(tupstore, tupdesc, dvalues, nulls);

					if (!is_root_leaf)
						next_off = SGLT_GET_NEXTOFFSET(leafTuple);
				}

				cur_off = is_root_leaf ? OffsetNumberNext(cur_off) : next_off;
			}
			if (!is_root_leaf && cur_off != InvalidOffsetNumber)
				gevel_report_corruption(index, blkno, "corrupted tuple chain");
		}
		else
		{
			ItemId			iid;
			SpGistDeadTuple dt;
			SpGistInnerTuple innerTuple;
			SpGistNodeTuple node;
			char		   *tupend;
			int				i;
			ItemPointerData children_buf[64];
			ItemPointerData *children;
			int				nchildren = 0;

			if (gevel_spgist_slot_mark(visited, blkno, offset, PageGetLSN(p)))
				continue;

			iid = PageGetItemId(p, offset);
			dt = (SpGistDeadTuple) PageGetItem(p, iid);
			if (dt->tupstate == SPGIST_REDIRECT)
			{
				gevel_spgist_stack_push(&stack, &dt->pointer, level);
				continue;
			}
			if (dt->tupstate != SPGIST_LIVE)
				continue;

			innerTuple = (SpGistInnerTuple) dt;
			tupend = (char *) dt + ItemIdGetLength(iid);
			if (innerTuple->prefixSize > 0 &&
				gevel_value_size(SGITDATAPTR(innerTuple), tupend, state.attPrefixType.attlen) == 0)
				gevel_report_corruption(index, blkno, "corrupted tuple");
			children = (innerTuple->nNodes > (int) lengthof(children_buf))
						   ? (ItemPointerData *) palloc(sizeof(ItemPointerData) * innerTuple->nNodes)
						   : children_buf;

			SGITITERATE(innerTuple, i, node)
			{
				ItemPointerData tup_tid;
				ItemPointerData ptr_tid;
				MemoryContext	tupctx;

				gevel_spgist_check_node(index, blkno, node, tupend);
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
					dvalues[5] = SGITDATUM(innerTuple, &state);
					if (prefixType == TEXTOID)
						dvalues[5] = gevel_spgist_valid_text(dvalues[5]);
					nulls[5] = false;
				}

				if (OidIsValid(state.attLabelType.type) &&
					state.attLabelType.type != VOIDOID &&
					!IndexTupleHasNulls(node))
				{
					if (gevel_value_size(SGNTDATAPTR(node), (char *) node + IndexTupleSize(node),
										 state.attLabelType.attlen) == 0)
						gevel_report_corruption(index, blkno, "corrupted tuple");
					dvalues[6] = SGNTDATUM(node, &state);
					nulls[6] = false;
				}

				MemoryContextSwitchTo(tupctx);
				tuplestore_putvalues(tupstore, tupdesc, dvalues, nulls);

				children[nchildren++] = node->t_tid;
			}

			for (k = nchildren - 1; k >= 0; k--)
				gevel_spgist_stack_push(&stack, &children[k], level + 1);

			if (children != children_buf)
				pfree(children);
		}
	}

	pfree(stack.elems);
	pfree(dvalues);
	pfree(nulls);
	MemoryContextDelete(tmpctx);
	gevel_sset_destroy(visited);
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
