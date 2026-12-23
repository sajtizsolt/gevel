#ifndef GEVEL_H
#define GEVEL_H

#include "access/genam.h"
#include "access/itup.h"
#include "fmgr.h"
#include "funcapi.h"
#include "lib/stringinfo.h"
#include "storage/bufmgr.h"
#include "utils/rel.h"

#define INDEX_GET_ATTR(r, i)	TupleDescAttr((r)->rd_att, (i))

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

typedef struct gevel_vset_hash gevel_visited_hash;

typedef struct
{
	Relation				index;
	TupleDesc				tupdesc;
	Tuplestorestate		   *tupstore;
	bool					include_tids;
	int						idx_natts;
	Datum				   *dvalues;
	bool				   *nulls;
	MemoryContext			tmpctx;
} GevelTreePrintCtx;

typedef void (*GevelStatRecordEmitFn)(ReturnSetInfo *rsinfo, Relation heapRel,
									  Relation index, Oid idxOid);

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

static inline bool
gevel_blkno_in_range(Relation rel, BlockNumber blk, BlockNumber *totalBlocks)
{
	if (!BlockNumberIsValid(blk))
		return false;
	if (blk >= *totalBlocks)
		*totalBlocks = RelationGetNumberOfBlocks(rel);
	return blk < *totalBlocks;
}

#define gevel_index_close(r)	index_close((r), AccessShareLock)

extern gevel_visited_hash *gevel_visited_init(uint32 nelems);
extern bool gevel_visited_mark(gevel_visited_hash *set, uint64 key);
extern void gevel_visited_free(gevel_visited_hash *set);
extern Datum gevel_copy_datum(Datum val, bool typbyval, int16 typlen);
extern void gevel_extract_index_attrs(Relation index, TupleDesc outTupdesc,
									  IndexTuple ituple, int max_natts,
									  bool force_null, Datum *dvalues, bool *nulls);
extern text *gevel_stringinfo_to_text(StringInfo buf);
extern ReturnSetInfo *gevel_get_materialized_rsinfo(PG_FUNCTION_ARGS);
extern Tuplestorestate *gevel_init_materialized_srf(ReturnSetInfo *rsinfo, TupleDesc tupdesc);
extern text *gevel_format_idx_stat(const IdxStat *info);
extern void gevel_put_idx_stat_record(ReturnSetInfo *rsinfo, Oid idxOid, const IdxStat *info);
extern Oid	gevel_resolve_index_col_type(Relation index, int colno, Oid storedType, List **exprs);
extern Buffer gevel_read_lock_buffer(Relation rel, BlockNumber blkno, BufferAccessStrategy strategy);
extern Oid	gevel_resolve_index_oid(PG_FUNCTION_ARGS);
extern Oid	gevel_resolve_index_name(PG_FUNCTION_ARGS);
extern Relation gevel_index_open(Oid relOid, Oid expectedAmOid);
extern void gevel_open_heap_and_index(Oid indexOid, Oid expectedAmOid,
									  Relation *heapRelOut, Relation *indexRelOut);
extern Datum gevel_stat_record_common(PG_FUNCTION_ARGS, Oid amOid, bool needHeap,
									  GevelStatRecordEmitFn emit);
extern bool gevel_tree_print_begin(PG_FUNCTION_ARGS, Oid amOid, bool textarg,
								   GevelTreePrintCtx *ctx);
extern void gevel_tree_print_end(GevelTreePrintCtx *ctx);

#endif							/* GEVEL_H */
