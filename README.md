# gevel

`gevel` is a PostgreSQL extension for inspecting and visualizing index internal structures (GiST, GIN, SP-GiST, B-Tree, and BRIN).

This is a fork of the [original](http://www.sigaev.ru/git/gitweb.cgi?p=gevel.git;a=summary) *gevel* implementation by *Teodor Sigaev*, modernized for currently maintained PostgreSQL versions.

## Supported PostgreSQL Versions

Only the currently maintained PostgreSQL versions (**15, 16, 17, 18, and 19**) are supported, with a focus on the latest release (**19**).

Use an up-to-date minor release: before 15.20, 16.16, 17.12 and 18.7, a PostgreSQL bug can crash the server when one `SELECT` list prints several indexes with different key types.

## Quick Start (Docker)

```bash
docker build -t gevel .
docker run --name gevel-test -e POSTGRES_PASSWORD=postgres -p 127.0.0.1:5432:5432 -d gevel
until docker exec gevel-test pg_isready -h localhost; do sleep 1; done
docker exec -it gevel-test psql -U postgres -c "CREATE SCHEMA gevel; CREATE EXTENSION gevel SCHEMA gevel;"
docker exec -it gevel-test psql -U postgres
```

## Install to an Existing Database

Build and install using PGXS:

```bash
make
sudo make install
```

If `pg_config` is not in your `PATH`, specify it explicitly:

```bash
make PG_CONFIG=/path/to/pg_config
sudo make install PG_CONFIG=/path/to/pg_config
```

Then enable in your database, as a superuser and in a schema of its own:

```sql
BEGIN;
CREATE SCHEMA gevel;
CREATE EXTENSION gevel SCHEMA gevel;
COMMIT;
```

If the schema already exists, check who owns it: its owner could replace the functions.

Always call the functions with the schema name, as below. Without it, another user's function of the same name can run instead, with your superuser privileges. If another user owns the database, they can also change what `regclass` means, so run this first in each session:

```sql
SET search_path = pg_catalog, public;
```

## Running Tests

Run the regression tests against a running PostgreSQL server:

```bash
make installcheck
```

## Usage Examples

All inspection functions accept either `text` (qualified relation name) or `regclass` (e.g., `'my_idx'::regclass` or `pg_stat_user_indexes.indexrelid::regclass`). Execution requires superuser privileges.

Each `*_stat` / `gin_statpage` function also has a structured tabular `*_stat_record` variant that returns typed columns and automatically expands partitioned indexes across their leaf partitions.

Note that `gist_stat`/`gist_stat_record` and `btree_stat`/`btree_stat_record` report live reachable tree pages (excluding `VACUUM`-deleted pages awaiting reuse; compare with `pg_relation_size()`), and `gist_print` resolves polymorphic `multirange_ops` keys to their concrete range type.

An index that is still being built is refused, since reading it could break it. A damaged page usually raises an error. But damage inside a value, such as a BRIN `minmax_multi` summary, can crash the server in PostgreSQL's own code, as it can in an index scan: inspect a damaged index on a copy of the server.

### GiST
```sql
SELECT gevel.gist_stat('my_gist_idx'::regclass);
SELECT * FROM gevel.gist_stat_record('my_gist_idx'::regclass);
SELECT gevel.gist_tree('my_gist_idx'::regclass, 2);
SELECT * FROM gevel.gist_print('my_gist_idx'::regclass) AS t(level int, valid bool, box box);
-- Optional trailing (tid, target_tid) columns expose tuple and downlink/heap TIDs:
SELECT * FROM gevel.gist_print('my_gist_idx'::regclass) AS t(level int, valid bool, box box, tid tid, target_tid tid);
```

For `inet_ops`, internal keys show the smallest network containing their subtree (`NULL` if it mixes IPv4 and IPv6). For intarray's `gist__int_ops`, internal keys with many elements show the bounds of ranges.

The keys of `btree_gist`, `pg_trgm`, `hstore` and `ltree` have no text form, so selecting them fails. Leave them out of the `SELECT` list:

```sql
SELECT level, valid, target_tid
FROM gevel.gist_print('my_btree_gist_idx'::regclass) AS t(level int, valid bool, key gbtreekey8, tid tid, target_tid tid);
```

### B-Tree
```sql
SELECT gevel.btree_stat('my_btree_idx'::regclass);
SELECT * FROM gevel.btree_stat_record('my_btree_idx'::regclass);
SELECT gevel.btree_tree('my_btree_idx'::regclass, 2);
SELECT * FROM gevel.btree_print('my_btree_idx'::regclass) AS t(level int, valid bool, val int);
-- Optional trailing (tid, target_tid) columns expose tuple and posting-list/downlink TIDs:
SELECT * FROM gevel.btree_print('my_btree_idx'::regclass) AS t(level int, valid bool, val int, tid tid, target_tid tid);
```

### GIN
```sql
SELECT gevel.gin_statpage('my_gin_idx'::regclass);
SELECT * FROM gevel.gin_statpage_record('my_gin_idx'::regclass);
SELECT * FROM gevel.gin_stat('my_gin_idx'::regclass) AS t(value text, nrow int);
SELECT gevel.gin_count_estimate('my_gin_idx'::regclass, pg_catalog.to_tsquery('english', 'query'));
```

`gin_stat` includes entries still in the pending list (`fastupdate = on`). It reads the first column; for others, pass the column number, starting from 0: `gevel.gin_stat('my_gin_idx'::regclass, 1)`. Up to three rows have a NULL `value`: for NULL elements, for empty values (such as `'{}'`), and for NULL columns, in this order.

`gin_count_estimate` counts what the index knows: deleted rows count until `VACUUM` removes them, and a phrase or a weight (`'cat:A'`) counts every row that could match, because the index stores neither positions nor weights. It counts each row once while the matches fit in `maintenance_work_mem`; 64 MB covers about 8 GB of table pages.

### SP-GiST
```sql
SELECT gevel.spgist_stat('my_spgist_idx'::regclass);
SELECT * FROM gevel.spgist_stat_record('my_spgist_idx'::regclass);
SELECT * FROM gevel.spgist_print('my_spgist_idx'::regclass)
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point);
-- Covering SP-GiST indexes with INCLUDE columns expose included columns after `leaf`:
SELECT * FROM gevel.spgist_print('my_spgist_inc_idx'::regclass)
  AS t(tid tid, allthesame bool, node int, level int, tid_pointer tid, prefix point, label int, leaf point, payload text);
```

Text prefixes and leaves can start or end inside a multibyte character; its bytes are shown as `\xHH`.

### BRIN
```sql
SELECT gevel.brin_stat('my_brin_idx'::regclass);
SELECT * FROM gevel.brin_stat_record('my_brin_idx'::regclass);
SELECT gevel.brin_print('my_brin_idx'::regclass);
SELECT * FROM gevel.brin_print_record('my_brin_idx'::regclass);
```

## Uninstall

```sql
DROP EXTENSION gevel;
DROP SCHEMA gevel;
```

```bash
sudo make uninstall
```

## License

The original *gevel* was written by Oleg Bartunov, Teodor Sigaev and Daria Lepikhova. Its development version, which this fork started from, is released under the GNU General Public License, version 2 (June 1991), and so is this fork: see [LICENSE](LICENSE). It has been modified since October 2021, as the git history shows.
