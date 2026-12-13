\echo Use "CREATE EXTENSION gevel" to load this file. \quit

CREATE OR REPLACE FUNCTION gist_tree(text)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_tree(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_tree(text, int4)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_tree(regclass, int4)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_stat(text)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_stat(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'gist_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_stat_record(
	IN name text,
	OUT relid regclass,
	OUT levels int4,
	OUT pages int8,
	OUT leaf_pages int8,
	OUT tuples int8,
	OUT invalid_tuples int8,
	OUT leaf_tuples int8,
	OUT tuples_size int8,
	OUT leaf_tuples_size int8,
	OUT total_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gist_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_stat_record(
	IN rel regclass,
	OUT relid regclass,
	OUT levels int4,
	OUT pages int8,
	OUT leaf_pages int8,
	OUT tuples int8,
	OUT invalid_tuples int8,
	OUT leaf_tuples int8,
	OUT tuples_size int8,
	OUT leaf_tuples_size int8,
	OUT total_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gist_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_print(text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gist_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gist_print(regclass)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gist_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_stat(text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_stat(regclass)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_stat(text, int4)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_stat(regclass, int4)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_statpage(text)
RETURNS text
AS 'MODULE_PATHNAME', 'gin_statpage'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_statpage(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'gin_statpage'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_statpage_record(
	IN name text,
	OUT relid regclass,
	OUT total_pages int8,
	OUT deleted_pages int8,
	OUT empty_data_pages int8,
	OUT pending_pages int8,
	OUT data_pages int8,
	OUT data_inner_pages int8,
	OUT data_leaf_pages int8,
	OUT data_inner_free_space int8,
	OUT data_leaf_free_space int8,
	OUT data_inner_tuples_count int8,
	OUT data_leaf_iptrs_count int8,
	OUT entry_pages int8,
	OUT entry_inner_pages int8,
	OUT entry_leaf_pages int8,
	OUT entry_inner_free_space int8,
	OUT entry_leaf_free_space int8,
	OUT entry_inner_tuples_count int8,
	OUT entry_leaf_tuples_count int8,
	OUT entry_posting_size int8,
	OUT entry_posting_count int8,
	OUT entry_attr_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_statpage_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_statpage_record(
	IN rel regclass,
	OUT relid regclass,
	OUT total_pages int8,
	OUT deleted_pages int8,
	OUT empty_data_pages int8,
	OUT pending_pages int8,
	OUT data_pages int8,
	OUT data_inner_pages int8,
	OUT data_leaf_pages int8,
	OUT data_inner_free_space int8,
	OUT data_leaf_free_space int8,
	OUT data_inner_tuples_count int8,
	OUT data_leaf_iptrs_count int8,
	OUT entry_pages int8,
	OUT entry_inner_pages int8,
	OUT entry_leaf_pages int8,
	OUT entry_inner_free_space int8,
	OUT entry_leaf_free_space int8,
	OUT entry_inner_tuples_count int8,
	OUT entry_leaf_tuples_count int8,
	OUT entry_posting_size int8,
	OUT entry_posting_count int8,
	OUT entry_attr_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'gin_statpage_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_count_estimate(text, tsquery)
RETURNS bigint
AS 'MODULE_PATHNAME', 'gin_count_estimate'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION gin_count_estimate(regclass, tsquery)
RETURNS bigint
AS 'MODULE_PATHNAME', 'gin_count_estimate'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_stat(text)
RETURNS text
AS 'MODULE_PATHNAME', 'spgist_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_stat(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'spgist_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_stat_record(
	IN name text,
	OUT relid regclass,
	OUT total_pages int8,
	OUT deleted_pages int8,
	OUT inner_pages int8,
	OUT leaf_pages int8,
	OUT empty_pages int8,
	OUT used_space int8,
	OUT used_inner_space int8,
	OUT used_leaf_space int8,
	OUT free_space int8,
	OUT fill_ratio float8,
	OUT leaf_tuples int8,
	OUT inner_tuples int8,
	OUT inner_all_the_same int8,
	OUT leaf_placeholders int8,
	OUT inner_placeholders int8,
	OUT leaf_redirects int8,
	OUT inner_redirects int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'spgist_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_stat_record(
	IN rel regclass,
	OUT relid regclass,
	OUT total_pages int8,
	OUT deleted_pages int8,
	OUT inner_pages int8,
	OUT leaf_pages int8,
	OUT empty_pages int8,
	OUT used_space int8,
	OUT used_inner_space int8,
	OUT used_leaf_space int8,
	OUT free_space int8,
	OUT fill_ratio float8,
	OUT leaf_tuples int8,
	OUT inner_tuples int8,
	OUT inner_all_the_same int8,
	OUT leaf_placeholders int8,
	OUT inner_placeholders int8,
	OUT leaf_redirects int8,
	OUT inner_redirects int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'spgist_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_print(text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'spgist_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION spgist_print(regclass)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'spgist_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_stat(text)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_stat(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_stat_record(
	IN name text,
	OUT relid regclass,
	OUT levels int4,
	OUT pages int8,
	OUT leaf_pages int8,
	OUT tuples int8,
	OUT invalid_tuples int8,
	OUT leaf_tuples int8,
	OUT tuples_size int8,
	OUT leaf_tuples_size int8,
	OUT total_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'btree_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_stat_record(
	IN rel regclass,
	OUT relid regclass,
	OUT levels int4,
	OUT pages int8,
	OUT leaf_pages int8,
	OUT tuples int8,
	OUT invalid_tuples int8,
	OUT leaf_tuples int8,
	OUT tuples_size int8,
	OUT leaf_tuples_size int8,
	OUT total_size int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'btree_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_tree(text)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_tree(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_tree(text, int4)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_tree(regclass, int4)
RETURNS text
AS 'MODULE_PATHNAME', 'btree_tree'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_print(text)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'btree_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION btree_print(regclass)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'btree_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_stat(text)
RETURNS text
AS 'MODULE_PATHNAME', 'brin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_stat(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'brin_stat'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_stat_record(
	IN name text,
	OUT relid regclass,
	OUT revmap_pages int8,
	OUT unsummarized_ranges int8,
	OUT regular_pages int8,
	OUT tuples int8,
	OUT used_space int8,
	OUT free_space int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'brin_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_stat_record(
	IN rel regclass,
	OUT relid regclass,
	OUT revmap_pages int8,
	OUT unsummarized_ranges int8,
	OUT regular_pages int8,
	OUT tuples int8,
	OUT used_space int8,
	OUT free_space int8
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'brin_stat_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_print(text)
RETURNS text
AS 'MODULE_PATHNAME', 'brin_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_print(regclass)
RETURNS text
AS 'MODULE_PATHNAME', 'brin_print'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_print_record(
	IN name text,
	OUT start_block int8,
	OUT end_block int8,
	OUT summarized bool,
	OUT tid tid,
	OUT tuple_size int4,
	OUT placeholder bool,
	OUT empty_range bool,
	OUT "values" text
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'brin_print_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

CREATE OR REPLACE FUNCTION brin_print_record(
	IN rel regclass,
	OUT start_block int8,
	OUT end_block int8,
	OUT summarized bool,
	OUT tid tid,
	OUT tuple_size int4,
	OUT placeholder bool,
	OUT empty_range bool,
	OUT "values" text
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'brin_print_record'
LANGUAGE C STRICT VOLATILE PARALLEL RESTRICTED;

REVOKE ALL ON FUNCTION gist_tree(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_tree(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_tree(text, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_tree(regclass, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_stat(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_stat(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_stat_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_stat_record(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_print(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gist_print(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_stat(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_stat(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_stat(text, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_stat(regclass, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_statpage(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_statpage(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_statpage_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_statpage_record(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_count_estimate(text, tsquery) FROM PUBLIC;
REVOKE ALL ON FUNCTION gin_count_estimate(regclass, tsquery) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_stat(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_stat(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_stat_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_stat_record(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_print(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION spgist_print(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_stat(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_stat(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_stat_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_stat_record(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_tree(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_tree(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_tree(text, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_tree(regclass, int4) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_print(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION btree_print(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_stat(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_stat(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_stat_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_stat_record(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_print(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_print(regclass) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_print_record(text) FROM PUBLIC;
REVOKE ALL ON FUNCTION brin_print_record(regclass) FROM PUBLIC;
