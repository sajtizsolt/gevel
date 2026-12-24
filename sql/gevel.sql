-- ================================================================
-- Gevel Extension Regression Test Suite
-- ================================================================

SET extra_float_digits = 0;
SET synchronous_commit = on;   -- LP_DEAD marking needs flushed commits

CREATE EXTENSION gevel;

-- ================================================================
-- 1. GiST Index Inspection
-- ================================================================
CREATE TABLE test_gist (id int, b box);
INSERT INTO test_gist VALUES 
  (1, box(point(0,0), point(1,1))),
  (2, box(point(2,2), point(3,3)));
CREATE INDEX idx_test_gist ON test_gist USING gist(b);

SELECT gist_stat('idx_test_gist');
SELECT gist_tree('idx_test_gist');
SELECT gist_tree('idx_test_gist', 1);
SELECT * FROM gist_print('idx_test_gist') AS t(level int, valid bool, b box)
  ORDER BY b::text;

-- ================================================================
-- 2. B-Tree Index Inspection (Multi-Column & Covering INCLUDE)
-- ================================================================
CREATE TABLE test_btree (id int, val text);
INSERT INTO test_btree VALUES 
  (1, 'apple'),
  (2, 'banana'),
  (3, 'cherry');
CREATE INDEX idx_test_btree ON test_btree USING btree(id, val);

SELECT btree_stat('idx_test_btree');
SELECT btree_tree('idx_test_btree');
SELECT btree_tree('idx_test_btree', 1);
SELECT * FROM btree_print('idx_test_btree') AS t(level int, valid bool, id int, val text)
  ORDER BY level, id;

-- Covering index with non-key INCLUDE column
CREATE TABLE test_btree_inc (id int, payload text);
INSERT INTO test_btree_inc VALUES 
  (1, 'alpha'),
  (2, 'beta');
CREATE INDEX idx_test_btree_inc ON test_btree_inc (id) INCLUDE (payload);

SELECT btree_stat('idx_test_btree_inc');
SELECT * FROM btree_print('idx_test_btree_inc') AS t(level int, valid bool, id int, payload text)
  ORDER BY level, id;

-- ================================================================
-- 3. GIN Index Inspection (Single & Multi-Column)
-- ================================================================
CREATE TABLE test_gin (doc tsvector, arr int[]);
INSERT INTO test_gin VALUES 
  (to_tsvector('english', 'postgresql index inspection'), ARRAY[10, 20]);
CREATE INDEX idx_test_gin_ts ON test_gin USING gin(doc);
CREATE INDEX idx_test_gin_arr ON test_gin USING gin(arr);

SELECT gin_statpage('idx_test_gin_ts');
SELECT * FROM gin_stat('idx_test_gin_arr') AS t(val int, nrow int)
  ORDER BY val;
SELECT gin_count_estimate('idx_test_gin_ts', to_tsquery('english', 'postgresql'));

-- Multi-column GIN index with column offset
CREATE TABLE test_gin_multi (doc tsvector, arr int[]);
INSERT INTO test_gin_multi VALUES 
  (to_tsvector('english', 'multi column gin'), ARRAY[1, 2]);
CREATE INDEX idx_test_gin_multi ON test_gin_multi USING gin(doc, arr);

SELECT * FROM gin_stat('idx_test_gin_multi', 0) AS t(val text, nrow int)
  ORDER BY val;
SELECT * FROM gin_stat('idx_test_gin_multi', 1) AS t(val int, nrow int)
  ORDER BY val;

-- GIN posting tree with many occurrences
CREATE TABLE test_gin_posting (doc tsvector);
INSERT INTO test_gin_posting SELECT to_tsvector('english', 'common term' || (g % 5)::text) FROM generate_series(1, 1000) g;
CREATE INDEX idx_test_gin_posting ON test_gin_posting USING gin(doc);

SELECT gin_statpage('idx_test_gin_posting');
SELECT * FROM gin_stat('idx_test_gin_posting') AS t(val text, nrow int) WHERE val = 'common';

-- ================================================================
-- 4. SP-GiST Index Inspection (2D Points & Text Radix Tree)
-- ================================================================
CREATE TABLE test_spgist (p point);
INSERT INTO test_spgist VALUES (point(1,1)), (point(2,2));
CREATE INDEX idx_test_spgist ON test_spgist USING spgist(p);

SELECT spgist_stat('idx_test_spgist');
SELECT * FROM spgist_print('idx_test_spgist')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point)
  ORDER BY tid;

-- SP-GiST text index with prefixes and inner nodes
CREATE TABLE test_spgist_text (t text);
INSERT INTO test_spgist_text VALUES ('apple'), ('application'), ('apply'), ('banana');
CREATE INDEX idx_test_spgist_text ON test_spgist_text USING spgist(t);

SELECT spgist_stat('idx_test_spgist_text');
SELECT level, allthesame, node, prefix, label, leaf
  FROM spgist_print('idx_test_spgist_text')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix text, label int2, leaf text)
  ORDER BY level, node, leaf, prefix;

-- SP-GiST polygon index (leaf is box, distinct from indexed type polygon)
CREATE TABLE test_spgist_poly (poly polygon);
INSERT INTO test_spgist_poly VALUES ('((0,0),(1,1),(1,0))'::polygon);
CREATE INDEX idx_test_spgist_poly ON test_spgist_poly USING spgist(poly);

SELECT level, leaf FROM spgist_print('idx_test_spgist_poly')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix box, label int, leaf box);

-- SP-GiST range index (polymorphic pseudo-type resolution)
CREATE TABLE test_spgist_range (r int4range);
INSERT INTO test_spgist_range VALUES ('[10, 20)'), ('[30, 40)');
CREATE INDEX idx_test_spgist_range ON test_spgist_range USING spgist(r);

SELECT level, leaf FROM spgist_print('idx_test_spgist_range')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix int4range, label int, leaf int4range)
  ORDER BY leaf;

-- SP-GiST index with NULL values
CREATE TABLE test_spgist_null (t text);
INSERT INTO test_spgist_null VALUES ('hello'), (NULL);
CREATE INDEX idx_test_spgist_null ON test_spgist_null USING spgist(t);

SELECT tid, level, leaf FROM spgist_print('idx_test_spgist_null')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix text, label int2, leaf text)
  ORDER BY level, tid;

-- ================================================================
-- 5. BRIN Index Inspection
-- ================================================================
CREATE TABLE test_brin (id int);
INSERT INTO test_brin SELECT generate_series(1, 100);
CREATE INDEX idx_test_brin ON test_brin USING brin(id);

SELECT brin_stat('idx_test_brin');
SELECT brin_print('idx_test_brin');

-- ================================================================
-- 6. Empty Index Handling Across All Access Methods
-- ================================================================
CREATE TABLE test_empty (id int, b box, p point, arr int[]);
CREATE INDEX idx_empty_gist ON test_empty USING gist(b);
CREATE INDEX idx_empty_btree ON test_empty USING btree(id);
CREATE INDEX idx_empty_gin ON test_empty USING gin(arr);
CREATE INDEX idx_empty_spgist ON test_empty USING spgist(p);
CREATE INDEX idx_empty_brin ON test_empty USING brin(id);

SELECT gist_stat('idx_empty_gist');
SELECT gist_tree('idx_empty_gist');
SELECT * FROM gist_print('idx_empty_gist') AS t(level int, valid bool, b box);

SELECT btree_stat('idx_empty_btree');
SELECT btree_tree('idx_empty_btree');
SELECT * FROM btree_print('idx_empty_btree') AS t(level int, valid bool, id int);

SELECT gin_statpage('idx_empty_gin');
SELECT * FROM gin_stat('idx_empty_gin') AS t(val int, nrow int);

SELECT spgist_stat('idx_empty_spgist');
SELECT * FROM spgist_print('idx_empty_spgist')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point);

SELECT brin_stat('idx_empty_brin');
SELECT brin_print('idx_empty_brin');

-- ================================================================
-- 7. Defensive Error Handling & Guidance
-- ================================================================
-- Non-existent index
DO $$
BEGIN
  PERFORM btree_stat('non_existent_index');
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled error: %', SQLERRM;
END $$;

-- Wrong access method
DO $$
BEGIN
  PERFORM btree_stat('idx_test_gist');
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled error: %', SQLERRM;
END $$;

-- Non-index relation (table instead of index)
DO $$
BEGIN
  PERFORM btree_stat('test_btree');
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled error: %', SQLERRM;
END $$;

-- Partitioned index guidance
CREATE TABLE test_part (id int) PARTITION BY RANGE (id);
CREATE TABLE test_part_1 PARTITION OF test_part FOR VALUES FROM (1) TO (100);
CREATE INDEX idx_test_part ON test_part (id);

DO $$
BEGIN
  PERFORM btree_stat('idx_test_part');
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled error: %', SQLERRM;
END $$;

-- Invalid column number for gin_stat
DO $$
BEGIN
  PERFORM * FROM gin_stat('idx_test_gin_arr', 99) AS t(val int, nrow int);
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled error: %', SQLERRM;
END $$;

-- Non-tsvector index for gin_count_estimate
DO $$
BEGIN
  PERFORM gin_count_estimate('idx_test_gin_arr', to_tsquery('english', 'postgresql'));
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled non-tsvector error: %', SQLERRM;
END $$;

-- Early termination (LIMIT 1) on SRFs
SELECT level, valid FROM gist_print('idx_test_gist') AS t(level int, valid bool, b box) LIMIT 1;
SELECT level, valid FROM btree_print('idx_test_btree') AS t(level int, valid bool, id int, val text) LIMIT 1;
SELECT val, nrow FROM gin_stat('idx_test_gin_arr') AS t(val int, nrow int) LIMIT 1;
SELECT tid, level FROM spgist_print('idx_test_spgist')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point) LIMIT 1;

-- Multi-level B-Tree (regression test for uninitialized maxlevel in btree_stat)
CREATE TABLE test_btree_multi (id int);
INSERT INTO test_btree_multi SELECT generate_series(1, 1000);
CREATE INDEX idx_test_btree_multi ON test_btree_multi USING btree (id);
SELECT btree_stat('idx_test_btree_multi');

-- GIN pending list (fastupdate = on): pending pages must not be counted as entryInnerPages
CREATE TABLE test_gin_pending (arr int[]) WITH (autovacuum_enabled = off);
CREATE INDEX idx_test_gin_pending ON test_gin_pending USING gin (arr) WITH (fastupdate = on);
INSERT INTO test_gin_pending SELECT ARRAY[i, i + 1] FROM generate_series(1, 50) AS i;
SELECT gin_statpage('idx_test_gin_pending');

-- SP-GiST redirect handling (DELETE + VACUUM on SP-GiST)
CREATE TABLE test_spgist_redir (p point);
INSERT INTO test_spgist_redir SELECT point(i, i) FROM generate_series(1, 200) AS i;
CREATE INDEX idx_test_spgist_redir ON test_spgist_redir USING spgist (p);
DELETE FROM test_spgist_redir WHERE p[0] <= 100;
VACUUM test_spgist_redir;
SELECT count(*) FILTER (WHERE tid_pointer IS NULL) = (SELECT count(*) FROM test_spgist_redir) AS spgist_redir_ok
FROM spgist_print('idx_test_spgist_redir')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point);

-- SP-GiST inet index inspection
CREATE TABLE test_spgist_inet (ip inet);
INSERT INTO test_spgist_inet VALUES ('192.168.1.1'), ('10.0.0.1'), ('172.16.0.1');
CREATE INDEX idx_test_spgist_inet ON test_spgist_inet USING spgist (ip);
SELECT count(*) = 3 AS spgist_inet_ok
FROM spgist_print('idx_test_spgist_inet')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix inet, label int4, leaf inet);
DROP TABLE test_spgist_inet;

-- Parallel safety & volatility: all gevel functions must be VOLATILE PARALLEL RESTRICTED
SELECT bool_and(p.provolatile = 'v' AND p.proparallel = 'r') AS all_volatile_parallel_restricted
FROM pg_proc p
JOIN pg_depend d ON d.objid = p.oid AND d.classid = 'pg_proc'::regclass
JOIN pg_extension e ON e.oid = d.refobjid AND d.refclassid = 'pg_extension'::regclass
WHERE e.extname = 'gevel';

-- Privilege checks: non-superuser must be denied at SQL and C levels
CREATE ROLE gevel_unpriv NOSUPERUSER;
DO $$
BEGIN
  SET LOCAL ROLE gevel_unpriv;
  PERFORM btree_stat('idx_test_btree');
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled unprivileged SQL error: %', SQLERRM;
END $$;
GRANT EXECUTE ON FUNCTION btree_stat(regclass) TO gevel_unpriv;
DO $$
BEGIN
  SET LOCAL ROLE gevel_unpriv;
  PERFORM btree_stat('idx_test_btree'::regclass);
EXCEPTION WHEN OTHERS THEN
  RAISE NOTICE 'Handled unprivileged C error: %', SQLERRM;
END $$;
REVOKE ALL ON FUNCTION btree_stat(regclass) FROM gevel_unpriv;
DROP ROLE gevel_unpriv;

-- Covering GiST index with non-key INCLUDE column
CREATE TABLE test_gist_inc (id int, b box, payload text);
INSERT INTO test_gist_inc VALUES
  (1, box(point(0,0), point(1,1)), 'alpha'),
  (2, box(point(2,2), point(3,3)), 'beta');
CREATE INDEX idx_test_gist_inc ON test_gist_inc USING gist (b) INCLUDE (payload);
SELECT * FROM gist_print('idx_test_gist_inc') AS t(level int, valid bool, b box, payload text)
  ORDER BY b::text;

-- GIN vacuumed 0-posting compressed entry tuples must not read out-of-bounds
CREATE TABLE test_gin_vac (arr int[]);
INSERT INTO test_gin_vac SELECT ARRAY[1, i] FROM generate_series(1, 20) AS i;
CREATE INDEX idx_test_gin_vac ON test_gin_vac USING gin (arr) WITH (fastupdate = off);
DELETE FROM test_gin_vac;
VACUUM test_gin_vac;
SELECT gin_statpage('idx_test_gin_vac');

-- ================================================================
-- 8. regclass Overloads, *_stat_record, TID Columns, and Edge Cases
-- ================================================================
-- regclass overloads
SELECT gist_stat('idx_test_gist'::regclass) = gist_stat('idx_test_gist') AS gist_regclass_ok;
SELECT btree_stat('idx_test_btree'::regclass) = btree_stat('idx_test_btree') AS btree_regclass_ok;
SELECT gin_statpage('idx_test_gin_ts'::regclass) = gin_statpage('idx_test_gin_ts') AS gin_regclass_ok;
SELECT gin_count_estimate('idx_test_gin_ts'::regclass, to_tsquery('english', 'postgresql')) = 1 AS gin_est_regclass_ok;
SELECT spgist_stat('idx_test_spgist'::regclass) = spgist_stat('idx_test_spgist') AS spgist_regclass_ok;
SELECT brin_stat('idx_test_brin'::regclass) = brin_stat('idx_test_brin') AS brin_regclass_ok;
SELECT brin_print('idx_test_brin'::regclass) = brin_print('idx_test_brin') AS brin_print_regclass_ok;

-- Structured *_stat_record & brin_print_record functions
SELECT relid, levels, pages, leaf_pages, tuples, invalid_tuples, leaf_tuples, tuples_size, leaf_tuples_size, total_size
FROM gist_stat_record('idx_test_gist'::regclass);

SELECT relid, levels, pages, leaf_pages, tuples, invalid_tuples, leaf_tuples, tuples_size, leaf_tuples_size, total_size
FROM btree_stat_record('idx_test_btree'::regclass);

SELECT relid, total_pages, deleted_pages, empty_data_pages, pending_pages, entry_pages, entry_leaf_tuples_count, entry_posting_count
FROM gin_statpage_record('idx_test_gin_ts'::regclass);

SELECT relid, total_pages, deleted_pages, inner_pages, leaf_pages, empty_pages, leaf_tuples, inner_tuples
FROM spgist_stat_record('idx_test_spgist'::regclass);

SELECT relid, revmap_pages, unsummarized_ranges, regular_pages, tuples, used_space, free_space
FROM brin_stat_record('idx_test_brin'::regclass);

SELECT start_block, end_block, summarized, tid, tuple_size, placeholder, empty_range, "values"
FROM brin_print_record('idx_test_brin'::regclass);

-- Partitioned index inspection via *_stat_record
INSERT INTO test_part VALUES (10), (20), (30);
CREATE TABLE test_part_2 PARTITION OF test_part FOR VALUES FROM (100) TO (200);
INSERT INTO test_part VALUES (110), (120);
SELECT relid::text, levels, pages, leaf_pages, tuples, leaf_tuples
FROM btree_stat_record('idx_test_part'::regclass)
ORDER BY relid::text;
-- The tables are locked before their indexes, or this could deadlock with TRUNCATE
BEGIN;
SELECT count(*) FROM btree_stat_record('idx_test_part'::regclass);
SELECT relation::regclass, mode FROM pg_locks
WHERE pid = pg_backend_pid() AND relation::regclass::text LIKE 'test_part%'
ORDER BY relation::regclass::text;
COMMIT;

-- Optional trailing (tid, target_tid) columns in gist_print and btree_print
SELECT level, valid, b, tid, target_tid
FROM gist_print('idx_test_gist'::regclass) AS t(level int, valid bool, b box, tid tid, target_tid tid)
ORDER BY tid;

SELECT level, valid, id, val, tid, target_tid
FROM btree_print('idx_test_btree'::regclass) AS t(level int, valid bool, id int, val text, tid tid, target_tid tid)
ORDER BY tid;

-- B-Tree deduplication posting list expansion in btree_print
CREATE TABLE test_btree_dedup (k int);
INSERT INTO test_btree_dedup SELECT 42 FROM generate_series(1, 20);
CREATE INDEX idx_test_btree_dedup ON test_btree_dedup USING btree (k);
SELECT count(*) = 20 AS dedup_expanded_rows,
       count(DISTINCT target_tid) = 20 AS dedup_distinct_tids
FROM btree_print('idx_test_btree_dedup'::regclass) AS t(level int, valid bool, k int, tid tid, target_tid tid);
SELECT leaf_tuples = 20 AS dedup_stat_leaf_tuples
FROM btree_stat_record('idx_test_btree_dedup'::regclass);
-- An index whose concurrent build failed or still runs must not be read
CREATE UNIQUE INDEX CONCURRENTLY idx_test_btree_unready ON test_btree_dedup (k);
SELECT btree_stat('idx_test_btree_unready'::regclass);
DROP TABLE test_btree_dedup;

-- SP-GiST covering index with INCLUDE column
CREATE TABLE test_spgist_inc (p point, payload text);
INSERT INTO test_spgist_inc VALUES (point(1, 1), 'alpha'), (point(2, 2), 'beta');
CREATE INDEX idx_test_spgist_inc ON test_spgist_inc USING spgist (p) INCLUDE (payload);
SELECT level, leaf, payload
FROM spgist_print('idx_test_spgist_inc'::regclass)
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point, payload text)
ORDER BY payload;
DROP TABLE test_spgist_inc;

-- GIN pending list (fastupdate = on) phrase query recheck lossy page count
CREATE TABLE test_gin_phrase (doc tsvector);
CREATE INDEX idx_test_gin_phrase ON test_gin_phrase USING gin (doc) WITH (fastupdate = on);
INSERT INTO test_gin_phrase VALUES (to_tsvector('english', 'quick brown fox'));
SELECT gin_count_estimate('idx_test_gin_phrase'::regclass, to_tsquery('english', 'quick <-> brown')) >= 1 AS gin_pending_phrase_ok;
DROP TABLE test_gin_phrase;

-- BRIN unsummarized ranges (middle desummarized + trailing insert) and post-inspection index scan
CREATE TABLE test_brin_unsumm (id int, pad text) WITH (autovacuum_enabled = off);
INSERT INTO test_brin_unsumm SELECT g, repeat('x', 200) FROM generate_series(1, 300) g;
CREATE INDEX idx_test_brin_unsumm ON test_brin_unsumm USING brin (id) WITH (pages_per_range = 1);
SELECT brin_desummarize_range('idx_test_brin_unsumm', 1);
INSERT INTO test_brin_unsumm SELECT g, repeat('x', 200) FROM generate_series(301, 450) g;
SELECT unsummarized_ranges >= 2 AS brin_unsumm_stat_rec_ok,
       regular_pages >= 1 AS brin_reg_pages_ok
FROM brin_stat_record('idx_test_brin_unsumm'::regclass);
SELECT count(*) FILTER (WHERE NOT summarized) >= 2 AS brin_unsumm_print_rec_ok,
       count(*) FILTER (WHERE summarized) >= 1 AS brin_summ_print_rec_ok
FROM brin_print_record('idx_test_brin_unsumm'::regclass);
SELECT brin_stat('idx_test_brin_unsumm'::regclass) LIKE '%Number of unsummarized ranges:%' AS brin_stat_ok,
       brin_print('idx_test_brin_unsumm'::regclass) LIKE '%summarized: no%' AS brin_print_ok;
BEGIN;
SET LOCAL enable_seqscan = off;
SELECT count(*) >= 1 AS brin_scan_after_inspect_ok FROM test_brin_unsumm WHERE id = 50;
COMMIT;
DROP TABLE test_brin_unsumm;

-- BRIN keeps the summaries of ranges that the table no longer has
CREATE TABLE test_brin_shrink (id int) WITH (autovacuum_enabled = off);
CREATE INDEX idx_test_brin_shrink ON test_brin_shrink USING brin (id) WITH (pages_per_range = 1);
BEGIN;
INSERT INTO test_brin_shrink SELECT generate_series(1, 500);
SELECT brin_summarize_new_values('idx_test_brin_shrink');
ROLLBACK;
VACUUM test_brin_shrink;
SELECT pg_relation_size('test_brin_shrink') AS table_size, tuples, unsummarized_ranges
FROM brin_stat_record('idx_test_brin_shrink');
SELECT start_block, end_block, "values" FROM brin_print_record('idx_test_brin_shrink');
DROP TABLE test_brin_shrink;

-- BRIN diverse opclasses: minmax_multi_ops, bloom_ops, range_inclusion_ops, all nulls, has nulls
CREATE TABLE test_brin_opclasses (
  a int,
  b int,
  r int4range,
  all_null int,
  has_null int
) WITH (autovacuum_enabled = off);
INSERT INTO test_brin_opclasses VALUES
  (1, 10, '[1,5)', NULL, 100),
  (2, 20, 'empty'::int4range, NULL, NULL),
  (3, 30, '[10,20)', NULL, 200);
CREATE INDEX idx_brin_mm ON test_brin_opclasses USING brin (a int4_minmax_multi_ops);
CREATE INDEX idx_brin_bloom ON test_brin_opclasses USING brin (b int4_bloom_ops);
CREATE INDEX idx_brin_rng ON test_brin_opclasses USING brin (r range_inclusion_ops);
CREATE INDEX idx_brin_nulls ON test_brin_opclasses USING brin (all_null, has_null);
SELECT relid, revmap_pages, unsummarized_ranges, regular_pages, tuples, used_space > 0 AS has_used_space
FROM brin_stat_record('idx_brin_mm'::regclass);
SELECT start_block, end_block, summarized, placeholder, empty_range, "values"
FROM brin_print_record('idx_brin_mm'::regclass);
SELECT relid, revmap_pages, unsummarized_ranges, regular_pages, tuples, used_space > 0 AS has_used_space
FROM brin_stat_record('idx_brin_bloom'::regclass);
SELECT start_block, end_block, summarized, placeholder, empty_range, "values" LIKE '{[{mode: hashed%nbits_set:%}]}' AS bloom_values_ok
FROM brin_print_record('idx_brin_bloom'::regclass);
SELECT relid, revmap_pages, unsummarized_ranges, regular_pages, tuples, used_space > 0 AS has_used_space
FROM brin_stat_record('idx_brin_rng'::regclass);
SELECT start_block, end_block, summarized, placeholder, empty_range, "values"
FROM brin_print_record('idx_brin_rng'::regclass);
SELECT relid, revmap_pages, unsummarized_ranges, regular_pages, tuples, used_space > 0 AS has_used_space
FROM brin_stat_record('idx_brin_nulls'::regclass);
SELECT start_block, end_block, summarized, placeholder, empty_range, "values"
FROM brin_print_record('idx_brin_nulls'::regclass);
DROP TABLE test_brin_opclasses;

-- Target-list ProjectSet early termination (LIMIT 1) across GIN, GiST, B-Tree, and SP-GiST
SELECT (SELECT gin_stat('idx_test_gin_ts') LIMIT 1) IS DISTINCT FROM NULL AS gin_ts_projectset_ok;
SELECT (SELECT gin_stat('idx_test_gin_arr') LIMIT 1) IS DISTINCT FROM NULL AS gin_arr_projectset_ok;
SELECT (SELECT gist_print('idx_test_gist') LIMIT 1) IS DISTINCT FROM NULL AS gist_projectset_ok;
SELECT (SELECT btree_print('idx_test_btree') LIMIT 1) IS DISTINCT FROM NULL AS btree_projectset_ok;
SELECT (SELECT spgist_print('idx_test_spgist') LIMIT 1) IS DISTINCT FROM NULL AS spgist_projectset_ok;

-- PL/pgSQL SRF loop aborted by RAISE EXCEPTION inside EXCEPTION WHEN OTHERS
DO $$
DECLARE r record;
BEGIN
  BEGIN
    FOR r IN SELECT * FROM gin_stat('idx_test_gin_arr') AS t(val int, nrow int) LOOP
      RAISE EXCEPTION 'abort gin_stat';
    END LOOP;
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE 'Caught SRF abort: %', SQLERRM;
  END;
  BEGIN
    FOR r IN SELECT * FROM gist_print('idx_test_gist') AS t(level int, valid bool, b box) LOOP
      RAISE EXCEPTION 'abort gist_print';
    END LOOP;
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE 'Caught SRF abort: %', SQLERRM;
  END;
  BEGIN
    FOR r IN SELECT * FROM btree_print('idx_test_btree') AS t(level int, valid bool, id int, val text) LOOP
      RAISE EXCEPTION 'abort btree_print';
    END LOOP;
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE 'Caught SRF abort: %', SQLERRM;
  END;
  BEGIN
    FOR r IN SELECT * FROM spgist_print('idx_test_spgist')
      AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point) LOOP
      RAISE EXCEPTION 'abort spgist_print';
    END LOOP;
  EXCEPTION WHEN OTHERS THEN
    RAISE NOTICE 'Caught SRF abort: %', SQLERRM;
  END;
END $$;

-- Multi-column GIN binary search on multi-level entry tree
CREATE TABLE test_gin_bsearch (c0 text[], c1 int[]);
INSERT INTO test_gin_bsearch
SELECT ARRAY['k_' || lpad(g::text, 4, '0')], ARRAY[g % 3]
FROM generate_series(1, 1500) g;
CREATE INDEX idx_test_gin_bsearch ON test_gin_bsearch USING gin (c0, c1);
SELECT entry_pages > 1 AS gin_bsearch_multi_entry_ok
FROM gin_statpage_record('idx_test_gin_bsearch'::regclass);
SELECT val, nrow
FROM gin_stat('idx_test_gin_bsearch'::regclass, 1) AS t(val int, nrow int)
ORDER BY val;
DROP TABLE test_gin_bsearch;

-- B-Tree LP_DEAD posting list accounting in btree_stat_record and btree_print
CREATE TABLE test_btree_dead (k int) WITH (autovacuum_enabled = off);
INSERT INTO test_btree_dead SELECT 1 FROM generate_series(1, 20);
INSERT INTO test_btree_dead SELECT 2 FROM generate_series(1, 5);
CREATE INDEX idx_test_btree_dead ON test_btree_dead USING btree (k);
DELETE FROM test_btree_dead WHERE k = 1;
BEGIN;
SET LOCAL enable_seqscan = off;
SET LOCAL enable_bitmapscan = off;
SELECT count(*) FROM test_btree_dead WHERE k = 1;
COMMIT;
SELECT tuples, invalid_tuples, leaf_tuples
FROM btree_stat_record('idx_test_btree_dead'::regclass);
SELECT valid, count(*)
FROM btree_print('idx_test_btree_dead'::regclass) AS t(level int, valid bool, k int)
GROUP BY valid
ORDER BY valid;
DROP TABLE test_btree_dead;

-- SP-GiST allTheSame inner node + NULL key with covering INCLUDE column
CREATE TABLE test_spgist_ats (p point, payload text);
INSERT INTO test_spgist_ats SELECT point(1, 1), 'v' || g FROM generate_series(1, 300) g;
INSERT INTO test_spgist_ats VALUES (NULL, 'null_row');
CREATE INDEX idx_test_spgist_ats ON test_spgist_ats USING spgist (p) INCLUDE (payload);
SELECT inner_all_the_same > 0 AS spgist_ats_inner_ok,
       leaf_tuples = 301 AS spgist_ats_leaves_ok
FROM spgist_stat_record('idx_test_spgist_ats'::regclass);
SELECT count(*) FILTER (WHERE allthesame) > 0 AS spgist_ats_print_inner_ok,
       count(*) FILTER (WHERE tid_pointer IS NULL) = 301 AS spgist_ats_print_leaves_ok,
       count(*) FILTER (WHERE tid_pointer IS NULL AND leaf IS NULL AND payload = 'null_row') = 1 AS spgist_ats_null_inc_ok,
       count(*) FILTER (WHERE tid_pointer IS NULL AND leaf::text = '(1,1)' AND payload LIKE 'v%') = 300 AS spgist_ats_key_inc_ok
FROM spgist_print('idx_test_spgist_ats'::regclass)
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point, payload text);
DROP TABLE test_spgist_ats;

-- GiST multirange_ops (ANYRANGEOID -> concrete range type), including expression index
CREATE TABLE test_gist_mr (mr int4multirange, r int4range);
INSERT INTO test_gist_mr
SELECT int4multirange(int4range(g, g + 2)), int4range(g, g + 2)
FROM generate_series(1, 20) g;
INSERT INTO test_gist_mr VALUES (NULL, NULL);
CREATE INDEX idx_test_gist_mr ON test_gist_mr USING gist (mr);
CREATE INDEX idx_test_gist_mr_expr ON test_gist_mr USING gist ((int4multirange(r)) multirange_ops);
SELECT count(*) FILTER (WHERE valid) = 21 AS mr_print_ok,
       count(*) FILTER (WHERE valid AND r IS NOT NULL) = 20 AS mr_nonnull_ok,
       min(lower(r)) = 1 AS mr_min_ok,
       max(upper(r)) = 22 AS mr_max_ok
FROM gist_print('idx_test_gist_mr'::regclass) AS t(level int, valid bool, r int4range);
SELECT count(*) FILTER (WHERE valid) = 21 AS mr_expr_print_ok,
       count(*) FILTER (WHERE valid AND r IS NOT NULL) = 20 AS mr_expr_nonnull_ok
FROM gist_print('idx_test_gist_mr_expr'::regclass) AS t(level int, valid bool, r int4range);
SELECT (SELECT gist_print('idx_test_gist_mr'::regclass) LIMIT 1) IS DISTINCT FROM NULL AS mr_projectset_ok;
DROP TABLE test_gist_mr;

-- GiST LP_DEAD leaf tuple key and INCLUDE preservation
CREATE TABLE test_gist_dead (b box, payload text) WITH (autovacuum_enabled = off);
INSERT INTO test_gist_dead
SELECT box(point(g, g), point(g + 1, g + 1)), 'row_' || g
FROM generate_series(1, 500) g;
CREATE INDEX idx_test_gist_dead ON test_gist_dead USING gist (b) INCLUDE (payload);
DELETE FROM test_gist_dead WHERE b && box(point(0, 0), point(200, 200));
BEGIN;
SET LOCAL enable_seqscan = off;
SET LOCAL enable_bitmapscan = off;
SELECT count(ctid) FROM test_gist_dead WHERE b && box(point(0, 0), point(200, 200));
COMMIT;
WITH st AS (
  SELECT invalid_tuples, leaf_tuples
  FROM gist_stat_record('idx_test_gist_dead'::regclass)
),
pr AS (
  SELECT count(*) FILTER (WHERE NOT valid) AS dead_rows,
         count(*) FILTER (WHERE NOT valid AND b IS NOT NULL AND payload IS NOT NULL) AS dead_with_attrs
  FROM gist_print('idx_test_gist_dead'::regclass)
    AS t(level int, valid bool, b box, payload text)
)
SELECT st.invalid_tuples > 0 AS has_invalid,
       st.leaf_tuples = 500 AS leaf_count_ok,
       pr.dead_rows = st.invalid_tuples AS dead_matches_stat,
       pr.dead_with_attrs = st.invalid_tuples AS dead_preserves_key_and_include
FROM st, pr;
DROP TABLE test_gist_dead;

-- Multi-column GiST with mixed NULL keys and INCLUDE
CREATE TABLE test_gist_multi_null (b box, r int4range, payload text);
INSERT INTO test_gist_multi_null VALUES
  (box(point(0, 0), point(1, 1)), '[1,5)', 'both'),
  (NULL, '[10,20)', 'null_b'),
  (box(point(3, 3), point(4, 4)), NULL, 'null_r'),
  (NULL, NULL, 'both_null');
CREATE INDEX idx_test_gist_multi_null ON test_gist_multi_null USING gist (b, r) INCLUDE (payload);
SELECT levels, pages, leaf_pages, tuples, invalid_tuples, leaf_tuples
FROM gist_stat_record('idx_test_gist_multi_null'::regclass);
SELECT level, valid, b, r, payload
FROM gist_print('idx_test_gist_multi_null'::regclass)
  AS t(level int, valid bool, b box, r int4range, payload text)
ORDER BY payload;
DROP TABLE test_gist_multi_null;

-- B-Tree name_ops (CSTRINGOID -> NAMEOID must zero-pad without heap over-read)
CREATE TABLE test_btree_name (n name, extra name);
INSERT INTO test_btree_name VALUES
  ('a', 'inc_a'),
  ('b', 'inc_b'),
  ('long_canary_name_value_0123456789_padding', 'inc_long');
CREATE INDEX idx_test_btree_name ON test_btree_name USING btree (n) INCLUDE (extra);
SELECT count(*) = 3 AS name_count_ok,
       bool_and(record_image_eq(ROW(n), ROW(n::text::name))) AS name_key_image_ok,
       bool_and(record_image_eq(ROW(extra), ROW(extra::text::name))) AS name_inc_image_ok
FROM btree_print('idx_test_btree_name'::regclass)
  AS t(level int, valid bool, n name, extra name);
SELECT bool_and(relname IS NULL OR record_image_eq(ROW(relname), ROW(relname::text::name))) AS pg_class_name_image_ok
FROM btree_print('pg_class_relname_nsp_index'::regclass)
  AS t(level int, valid bool, relname name, relnamespace oid);
DROP TABLE test_btree_name;

-- Unlogged GiST index inspection (fake LSN/NSN handling)
CREATE UNLOGGED TABLE test_gist_unlogged (b box);
INSERT INTO test_gist_unlogged
SELECT box(point(g, g), point(g + 1, g + 1))
FROM generate_series(1, 300) g;
CREATE INDEX idx_test_gist_unlogged ON test_gist_unlogged USING gist (b);
INSERT INTO test_gist_unlogged
SELECT box(point(g, g), point(g + 1, g + 1))
FROM generate_series(301, 500) g;
SELECT levels >= 2 AS unlogged_gist_levels_ok,
       leaf_tuples = 500 AS unlogged_gist_tuples_ok
FROM gist_stat_record('idx_test_gist_unlogged'::regclass);
DROP TABLE test_gist_unlogged;

-- Partitioned BRIN index via brin_stat_record
CREATE INDEX idx_test_part_brin ON test_part USING brin (id);
SELECT relid::text, revmap_pages, unsummarized_ranges, regular_pages, tuples
FROM brin_stat_record('idx_test_part_brin'::regclass)
ORDER BY relid::text;

-- ================================================================
-- 9. Error messages, GiST inet keys, GIN pending list, deep walks
-- ================================================================
-- Dangling OID
SELECT brin_stat(4000000000::oid::regclass);

-- GiST inet_ops stores GistInetKey, not inet: keys must decode to the heap values
CREATE TABLE test_gist_inet (ip inet);
INSERT INTO test_gist_inet VALUES ('192.168.1.1'), ('10.0.0.1/8'), ('172.16.0.1'), ('::1'), ('2001:db8::5/64');
CREATE INDEX idx_test_gist_inet ON test_gist_inet USING gist (ip inet_ops);
SELECT level, valid, ip FROM gist_print('idx_test_gist_inet') AS t(level int, valid bool, ip inet)
  ORDER BY ip;
DROP TABLE test_gist_inet;
-- An IPv6 row added to an IPv4-only tree must land in an IPv4 leaf (GiST penalty),
-- making exactly one mixed-family subtree, whose key is NULL
CREATE TABLE test_gist_inet_mix (ip inet);
INSERT INTO test_gist_inet_mix SELECT ('10.' || (g / 256) % 256 || '.' || g % 256 || '.1')::inet FROM generate_series(1, 2000) g;
CREATE INDEX idx_test_gist_inet_mix ON test_gist_inet_mix USING gist (ip inet_ops);
INSERT INTO test_gist_inet_mix VALUES ('2001:db8::1');
WITH p AS (SELECT * FROM gist_print('idx_test_gist_inet_mix') AS t(level int, valid bool, ip inet, tid tid, target_tid tid)),
     pairs AS (SELECT i.ip AS key, l.ip AS leaf_ip, (i.target_tid::text::point)[0] AS child
               FROM p i JOIN p l ON i.level = 1 AND l.level = 2
                AND (l.tid::text::point)[0] = (i.target_tid::text::point)[0])
SELECT (SELECT count(DISTINCT child) FROM pairs WHERE key IS NULL) = 1 AS one_null_key,
       (SELECT count(DISTINCT family(leaf_ip)) FROM pairs WHERE key IS NULL) = 2 AS null_key_subtree_mixes_families,
       (SELECT bool_and(leaf_ip <<= key) FROM pairs WHERE key IS NOT NULL) AS other_keys_contain_children,
       (SELECT count(*) FROM pairs) = (SELECT count(*) FROM test_gist_inet_mix) AS all_leaves_reached;
DROP TABLE test_gist_inet_mix;
-- cidr: a /8 entry added among /32 entries widens its subtree's key to /8, although
-- the addresses below still share more than 8 bits
CREATE TABLE test_gist_cidr (c cidr);
INSERT INTO test_gist_cidr SELECT ('10.0.' || (g / 256) % 256 || '.' || g % 256 || '/32')::cidr FROM generate_series(1, 2000) g;
CREATE INDEX idx_test_gist_cidr ON test_gist_cidr USING gist (c inet_ops);
INSERT INTO test_gist_cidr VALUES ('10.0.0.0/8');
WITH p AS (SELECT * FROM gist_print('idx_test_gist_cidr') AS t(level int, valid bool, c cidr, tid tid, target_tid tid)),
     pairs AS (SELECT i.c AS key, l.c AS leaf_c
               FROM p i JOIN p l ON i.level = 1 AND l.level = 2
                AND (l.tid::text::point)[0] = (i.target_tid::text::point)[0])
SELECT bool_and(leaf_c <<= key) AS internal_keys_contain_children,
       count(DISTINCT key) FILTER (WHERE masklen(key) = 8) = 1 AS one_key_widened_to_8,
       (SELECT count(*) FROM p WHERE level = 2) = 2001 AS all_leaves_printed
FROM pairs;
DROP TABLE test_gist_cidr;

-- gin_stat includes entries still in the pending list (fastupdate = on)
CREATE TABLE test_gin_pend2 (a int[], b int[]) WITH (autovacuum_enabled = off);
CREATE INDEX idx_test_gin_pend2 ON test_gin_pend2 USING gin (a, b)
  WITH (fastupdate = on, gin_pending_list_limit = 4096);
INSERT INTO test_gin_pend2 SELECT ARRAY[g % 7], ARRAY[g % 3] FROM generate_series(1, 300) g;
VACUUM test_gin_pend2;                       -- first batch now lives in the entry tree
INSERT INTO test_gin_pend2 SELECT ARRAY[g % 9], ARRAY[g % 4] FROM generate_series(1, 200) g;
INSERT INTO test_gin_pend2 VALUES (NULL, '{}'), ('{}', ARRAY[NULL::int]), ('{}', NULL), (ARRAY[-1], ARRAY[-1]);
SELECT pending_pages > 0 AS has_pending FROM gin_statpage_record('idx_test_gin_pend2');
CREATE TEMP TABLE gin_pend_before AS
  SELECT 0 AS col, v, nrow FROM gin_stat('idx_test_gin_pend2', 0) AS t(v int, nrow int)
  UNION ALL
  SELECT 1, v, nrow FROM gin_stat('idx_test_gin_pend2', 1) AS t(v int, nrow int);
SELECT col, v, nrow FROM gin_pend_before ORDER BY col, v NULLS LAST, nrow;
VACUUM test_gin_pend2;                       -- flush the pending list
SELECT pending_pages = 0 AS flushed FROM gin_statpage_record('idx_test_gin_pend2');
SELECT NOT EXISTS (
         SELECT col, v, nrow FROM gin_pend_before
         EXCEPT ALL
         (SELECT 0, v, nrow FROM gin_stat('idx_test_gin_pend2', 0) AS t(v int, nrow int)
          UNION ALL
          SELECT 1, v, nrow FROM gin_stat('idx_test_gin_pend2', 1) AS t(v int, nrow int)))
       AND (SELECT count(*) FROM gin_pend_before) =
           (SELECT count(*) FROM gin_stat('idx_test_gin_pend2', 0) AS t(v int, nrow int))
         + (SELECT count(*) FROM gin_stat('idx_test_gin_pend2', 1) AS t(v int, nrow int))
       AS same_before_and_after_flush;
DROP TABLE gin_pend_before, test_gin_pend2;

-- gin_count_estimate is exact although work_mem is too small for a bitmap of all rows,
-- also for a word that isn't spread evenly
CREATE TABLE test_gin_lossy (doc tsvector, pad text) WITH (fillfactor = 10);
INSERT INTO test_gin_lossy
SELECT to_tsvector('simple', 'x' || g || CASE WHEN g > 3000 OR g % 5 = 0 THEN ' word' ELSE '' END), repeat('p', 100)
FROM generate_series(1, 6000) g;
CREATE INDEX idx_test_gin_lossy ON test_gin_lossy USING gin (doc);
SET work_mem = '64kB';
SELECT gin_count_estimate('idx_test_gin_lossy', 'x:*') = 6000 AS prefix_ok,
       gin_count_estimate('idx_test_gin_lossy', 'word') = 3600 AS word_ok;
RESET work_mem;
DROP TABLE test_gin_lossy;

-- An interrupted flush leaves rows both in the pending list and in the tree: they count
-- once, also when neither the sort of the list nor the bitmap fits in work_mem
CREATE FUNCTION test_gin_cmp(text, text) RETURNS int IMMUTABLE LANGUAGE plpgsql AS $$
BEGIN
  -- 'zz' is compared with 'a' for the second time when 'a' is already in the tree
  IF $1 = 'zz' AND $1 <> $2 AND nextval('test_gin_cmp_seq') = 2 THEN
    RAISE EXCEPTION 'flush interrupted';
  END IF;
  RETURN bttextcmp($1, $2);
END $$;
CREATE SEQUENCE test_gin_cmp_seq;
CREATE OPERATOR CLASS test_gin_ops FOR TYPE tsvector USING gin AS
  OPERATOR 1 @@ (tsvector, tsquery),
  FUNCTION 1 test_gin_cmp(text, text),
  FUNCTION 2 gin_extract_tsvector(tsvector, internal, internal),
  FUNCTION 3 gin_extract_tsquery(tsvector, internal, int2, internal, internal, internal, internal),
  FUNCTION 4 gin_tsquery_consistent(internal, int2, tsvector, int4, internal, internal, internal, internal),
  STORAGE text;
CREATE TABLE test_gin_cut (doc tsvector, pad text) WITH (fillfactor = 10, autovacuum_enabled = off);
CREATE INDEX idx_test_gin_cut ON test_gin_cut USING gin (doc test_gin_ops) WITH (fastupdate = on);
INSERT INTO test_gin_cut
SELECT CASE WHEN g = 1500 THEN 'zz' ELSE 'a' END::tsvector, repeat('p', 500) FROM generate_series(1, 1500) g;
SELECT gin_clean_pending_list('idx_test_gin_cut');
SET work_mem = '64kB';
SELECT * FROM gin_stat('idx_test_gin_cut') AS t(word text, nrow int);
SELECT gin_count_estimate('idx_test_gin_cut', 'a');
RESET work_mem;
DROP TABLE test_gin_cut;
DROP OPERATOR FAMILY test_gin_ops USING gin;
DROP FUNCTION test_gin_cmp;
DROP SEQUENCE test_gin_cmp_seq;

-- GiST marks the keys above an empty range; printed keys must still hash like equal
-- values.  Compressed values stay compressed.
CREATE TABLE test_gist_mark (mr int4multirange, payload text);
ALTER TABLE test_gist_mark ALTER payload SET STORAGE MAIN;
INSERT INTO test_gist_mark SELECT int4multirange(int4range(g, g + 10)) FROM generate_series(1, 2000) g;
CREATE INDEX idx_test_gist_mark ON test_gist_mark USING gist (mr) INCLUDE (payload);
INSERT INTO test_gist_mark VALUES ('{}', repeat('x', 20000));
SELECT bool_and(hash_range(r) = hash_range(r::text::int4range)) AS keys_hash_ok,
       max(length(payload)) = 20000 AND max(pg_column_size(payload)) < 1000 AS still_compressed
FROM gist_print('idx_test_gist_mark') AS t(level int, valid bool, r int4range, payload text);
DROP TABLE test_gist_mark;

-- A chain of leaf tuples that VACUUM removed leaves a dead one, because a node points to
-- it.  Rows of an aborted transaction can be removed at once.
CREATE TABLE test_spgist_dead (p point) WITH (autovacuum_enabled = off);
CREATE INDEX idx_test_spgist_dead ON test_spgist_dead USING spgist (p);
BEGIN;
INSERT INTO test_spgist_dead SELECT point(g % 40, g / 40) FROM generate_series(1, 1600) g;
ROLLBACK;
VACUUM test_spgist_dead;
SELECT leaf_tuples, leaf_dead_tuples > 0 AS has_dead FROM spgist_stat_record('idx_test_spgist_dead');
DROP TABLE test_spgist_dead;

-- SP-GiST splits text inside multibyte characters, but must print valid text.  The
-- nodes of allTheSame tuples have labels, too.
CREATE TABLE test_spgist_split AS
  SELECT CASE WHEN g <= 400 THEN 'same' ELSE 'ab' || chr(224 + g % 20) || g END AS t FROM generate_series(1, 900) g;
CREATE INDEX idx_test_spgist_split ON test_spgist_split USING spgist (t);
SELECT count(upper(prefix)) > 0 AS prefixes_valid,
       bool_and(label IS NOT NULL) FILTER (WHERE allthesame) AS labels_shown
FROM spgist_print('idx_test_spgist_split')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix text, label int2, leaf text)
WHERE tid_pointer IS NOT NULL;
DROP TABLE test_spgist_split;

-- The functions in index expressions run as the index owner, not as the caller
CREATE ROLE gevel_owner;
CREATE FUNCTION test_owner_only(int) RETURNS int4range IMMUTABLE LANGUAGE plpgsql AS $$
BEGIN
  IF current_user <> 'gevel_owner' THEN
    RAISE EXCEPTION 'index expression evaluated as another user';
  END IF;
  RETURN '(,)';
END $$;
CREATE TABLE test_owner (r int4range);
INSERT INTO test_owner VALUES ('[1,3)');
ALTER TABLE test_owner OWNER TO gevel_owner;
CREATE INDEX idx_test_owner_gist ON test_owner USING gist (int4multirange(r * test_owner_only(1)) multirange_ops);
CREATE INDEX idx_test_owner_spgist ON test_owner USING spgist ((r * test_owner_only(1)));
SELECT r FROM gist_print('idx_test_owner_gist') AS t(level int, valid bool, r int4range);
SELECT leaf FROM spgist_print('idx_test_owner_spgist')
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix int4range, label int, leaf int4range);
DROP TABLE test_owner;
DROP FUNCTION test_owner_only;
DROP ROLE gevel_owner;

-- Deep B-Tree: the shared walker reaches every page once, in DFS order
CREATE TABLE test_btree_deep (k text);
INSERT INTO test_btree_deep SELECT lpad(g::text, 400, 'x') FROM generate_series(1, 8000) g;
CREATE INDEX idx_test_btree_deep ON test_btree_deep (k) WITH (deduplicate_items = off);
WITH s AS (SELECT * FROM btree_stat_record('idx_test_btree_deep')),
     lines AS (SELECT l FROM regexp_split_to_table(rtrim(btree_tree('idx_test_btree_deep'), E'\n'), E'\n') l),
     blks AS (SELECT (regexp_match(l, 'blk: (\d+)'))[1]::int AS blk FROM lines),
     pr AS (SELECT k, target_tid FROM btree_print('idx_test_btree_deep')
              AS t(level int, valid bool, k text, tid tid, target_tid tid), s
            WHERE level = s.levels)
SELECT s.levels >= 3 AS deep,
       s.pages = pg_relation_size('idx_test_btree_deep') / current_setting('block_size')::int - 1 AS stat_counts_every_page,
       (SELECT count(*) FROM blks) = s.pages AS tree_lists_every_page,
       (SELECT count(DISTINCT blk) FROM blks) = s.pages AS no_page_twice,
       s.leaf_tuples = 8000 AS leaf_tuples_ok,
       NOT EXISTS (SELECT k, ctid FROM test_btree_deep EXCEPT ALL SELECT * FROM pr)
       AND NOT EXISTS (SELECT * FROM pr EXCEPT ALL SELECT k, ctid FROM test_btree_deep) AS print_matches_heap
FROM s;
DROP TABLE test_btree_deep;

-- A damaged item count in a posting tree is an error, not a read past the page.  This
-- changes the file of a temporary index, when it is no longer in the few local buffers.
\c -
SET temp_buffers = 100;
SET ignore_checksum_failure = on;
SET client_min_messages = error;
CREATE TEMP TABLE test_gin_damage AS SELECT '{7}'::int[] AS a FROM generate_series(1, 40000);
CREATE INDEX idx_test_gin_damage ON test_gin_damage USING gin (a);
INSERT INTO test_gin_damage SELECT '{7}' FROM generate_series(1, 10);
SELECT * FROM gin_stat('idx_test_gin_damage') AS t(val int, nrow int);
CREATE TEMP TABLE test_filler AS SELECT repeat('x', 1000) FROM generate_series(1, 8000);
DO $$
DECLARE
  path text := pg_relation_filepath('idx_test_gin_damage');
  data bytea := pg_read_binary_file(path);
  pageend int := 4 * 8192;   -- of the first leaf page: its item count and flags are last
  lo oid;
BEGIN
  ASSERT get_byte(data, pageend - 2) = 131, 'not a compressed leaf page';
  data := overlay(data PLACING '\xffff03' FROM pageend - 3 FOR 3);
  lo := lo_from_bytea(0, data);
  PERFORM lo_export(lo, path), lo_unlink(lo);
END $$;
SELECT * FROM gin_stat('idx_test_gin_damage') AS t(val int, nrow int);
SELECT gin_statpage('idx_test_gin_damage');
RESET client_min_messages;

-- ================================================================
-- 10. Teardown
-- ================================================================
DROP TABLE test_gist, test_gist_inc, test_btree, test_btree_inc, test_btree_multi, test_gin, test_gin_multi, test_gin_posting, test_gin_pending,
           test_gin_vac, test_spgist, test_spgist_text, test_spgist_poly, test_spgist_range, test_spgist_null, test_spgist_redir, test_brin, test_empty, test_part;
DROP EXTENSION gevel;
