#include "postgres.h"

#include "access/brin_internal.h"
#include "access/brin_page.h"
#include "access/brin_revmap.h"
#include "access/brin_tuple.h"
#include "access/table.h"
#include "catalog/pg_am.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"
#include "utils/typcache.h"

#include "gevel.h"

#if PG_VERSION_NUM >= 170000
#define GEVEL_BRIN_REVMAP_INIT(index, ppr) brinRevmapInitialize(index, ppr)
#define GEVEL_BRIN_GET_TUPLE(revmap, blk, pbuf, poff, psize, lock) \
	brinGetTupleForHeapBlock(revmap, blk, pbuf, poff, psize, lock)
#else
#define GEVEL_BRIN_REVMAP_INIT(index, ppr) brinRevmapInitialize(index, ppr, NULL)
#define GEVEL_BRIN_GET_TUPLE(revmap, blk, pbuf, poff, psize, lock) \
	brinGetTupleForHeapBlock(revmap, blk, pbuf, poff, psize, lock, NULL)
#endif

typedef struct BrinPageStat
{
	uint32	numRevmapPages;
	uint32	numTuples;
	uint32	numUnsummarizedRanges;
	uint32	numRegularPages;
	uint64	freeSpace;
	uint64	usedSpace;
} BrinPageStat;

static BrinRevmap *
gevel_brin_revmap_init(Relation index, BlockNumber *pagesPerRange)
{
	BrinRevmap *revmap = GEVEL_BRIN_REVMAP_INIT(index, pagesPerRange);

	/* The loops over the ranges would never end */
	if (*pagesPerRange == 0)
		gevel_report_corruption(index, BRIN_METAPAGE_BLKNO, "corrupted page");
	return revmap;
}

static void
gevel_brin_compute_stat(Relation heapRel, Relation index, BrinPageStat *st)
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

	revmap = gevel_brin_revmap_init(index, &pagesPerRange);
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
	gevel_brin_compute_stat(heapRel, index, &st);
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
gevel_brin_emit_stat_record(ReturnSetInfo *rsinfo, Relation heapRel,
							Relation index, Oid idxOid)
{
	BrinPageStat	st;
	Datum			values[7];
	bool			nulls[7];

	gevel_brin_compute_stat(heapRel, index, &st);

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
									gevel_brin_emit_stat_record);
}

/* brin_deform_tuple() trusts a tuple, so make sure that its values end inside it */
static void
gevel_brin_check_tuple(Relation index, Buffer buf, BrinDesc *bdesc, BrinTuple *tup, Size size)
{
	char	   *tp = (char *) tup + BrinTupleDataOffset(tup);
	char	   *end = Min((char *) tup + size, (char *) BufferGetPage(buf) + BLCKSZ);
	Size		off = 0;
	int			col;
	int			j;

	for (col = 0; col < bdesc->bd_tupdesc->natts; col++)
	{
		/* No values are stored for a column that is all NULL */
		if (BrinTupleHasNulls(tup) && !att_isnull(col, (uint8 *) tup + SizeOfBrinTuple))
			continue;
		for (j = 0; j < bdesc->bd_info[col]->oi_nstored; j++)
		{
			TypeCacheEntry *type = bdesc->bd_info[col]->oi_typcache[j];
			Size		len = 0;

			if (tp + off < end)
			{
				off = att_align_pointer(off, type->typalign, type->typlen, tp + off);
				len = gevel_value_size(tp + off, end, type->typlen);
			}
			if (len == 0)
				gevel_report_corruption(index, BufferGetBlockNumber(buf), "corrupted tuple");
			off += len;
		}
	}
}

/*
 * Format already-deformed BRIN column summary values into buf using pre-cached outfuncs.
 */
static void
gevel_brin_format_values(StringInfo buf, BrinDesc *bdesc, FmgrInfo *outfuncs,
						 BrinMemTuple *dtup)
{
	/* Reset for each range: some output functions leave memory behind */
	MemoryContext oldcontext = MemoryContextSwitchTo(dtup->bt_context);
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
				if (j > 0)
					appendStringInfoString(buf, ", ");
				appendStringInfoString(buf, OutputFunctionCall(&outfuncs[idx++], bval->bv_values[j]));
			}
			if (bval->bv_hasnulls)
				appendStringInfoString(buf, "; has nulls");
			appendStringInfoChar(buf, ']');
		}
	}
	appendStringInfoChar(buf, '}');
	MemoryContextSwitchTo(oldcontext);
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

	revmap = gevel_brin_revmap_init(index, &pagesPerRange);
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
			{
				gevel_brin_check_tuple(index, buf, bdesc, tup, tupSize);
				brin_deform_tuple(bdesc, tup, dtup);
			}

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
				gevel_brin_format_values(&vals, bdesc, outfuncs, dtup);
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
