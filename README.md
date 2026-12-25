# DuckDB SQLite extension

The SQLite extension allows DuckDB to directly read and write data from a SQLite database file. The data can be queried directly from the underlying SQLite tables. Data can be loaded from SQLite tables into DuckDB tables, or vice versa.

## Reading Data from SQLite

To make a SQLite file accessible to DuckDB, use the `ATTACH` command, for example with the bundled `sakila.db` file:

```sql
ATTACH 'data/db/sakila.db' AS sakila;
USE sakila;
```

The tables in the file can be read as if they were normal DuckDB tables, but the underlying data is read directly from the SQLite tables in the file at query time.

```sql
SHOW TABLES;
```

You can query the tables using SQL, e.g. using the example queries from sakila-examples.sql

```sql
SELECT cat.name category_name,
       Sum(Ifnull(pay.amount, 0)) revenue
FROM   category cat
       LEFT JOIN film_category flm_cat
              ON cat.category_id = flm_cat.category_id
       LEFT JOIN film fil
              ON flm_cat.film_id = fil.film_id
       LEFT JOIN inventory inv
              ON fil.film_id = inv.film_id
       LEFT JOIN rental ren
              ON inv.inventory_id = ren.inventory_id
       LEFT JOIN payment pay
              ON ren.rental_id = pay.rental_id
GROUP  BY cat.name
ORDER  BY revenue DESC
LIMIT  5;
```

Columns declared as `TIME` or `TIME(p)` are read as DuckDB `TIME` values. They can contain text in SQLite's `HH:MM[:SS[.SSS]]` form (of a text with a date, the time of day is read) or the number of seconds since midnight:

```sql
-- CREATE TABLE opening_hours (opens TIME); INSERT INTO opening_hours VALUES ('09:30'), (34200.5);
SELECT opens FROM opening_hours;
-- 09:30:00
-- 09:30:00.5
```

## Opening SQLite Databases Directly

SQLite databases can also be opened directly and can be used transparently instead of a DuckDB database file. In any client, when connecting, a path to a SQLite database file can be provided and the SQLite database will be opened instead.

For example, with the shell:

```sql
$ > duckdb data/db/sakila.db
v0.9.1 401c8061c6
D SHOW tables;
┌────────────────────────┐
│          name          │
│        varchar         │
├────────────────────────┤
│ actor                  │
│ address                │
│ category               │
│ city                   │
│ country                │
│ customer               │
│ customer_list          │
│ film                   │
│ film_actor             │
│ film_category          │
│ film_list              │
│ film_text              │
│ inventory              │
│ language               │
│ payment                │
│ rental                 │
│ sales_by_film_category │
│ sales_by_store         │
│ staff                  │
│ staff_list             │
│ store                  │
├────────────────────────┤
│        21 rows         │
└────────────────────────┘
```

## Writing Data to SQLite

In addition to reading data from SQLite, the extension also allows you to create new SQLite database files, create tables, ingest data into SQLite and make other modifications to SQLite database files using standard SQL queries.

This allows you to use DuckDB to, for example, export data that is stored in a SQLite database to Parquet, or read data from a Parquet file into SQLite.

Below is a brief example of how to create a new SQLite database and load data into it.

```sql
ATTACH 'new_sqlite_database.db' AS sqlite_db (TYPE SQLITE);
CREATE TABLE sqlite_db.tbl(id INTEGER, name VARCHAR);
INSERT INTO sqlite_db.tbl VALUES (42, 'DuckDB');
```

The resulting SQLite database can then be read into from SQLite.

```sql
$r > sqlite3 new_sqlite_database.db
SQLite version 3.39.5 2022-10-14 20:58:05
sqlite> SELECT * FROM tbl;
id  name
--  ------
42  DuckDB
```

Many operations on SQLite tables are supported. All these operations directly modify the SQLite database, and the result of subsequent operations can then be read using SQLite.

Below is a list of supported operations.

###### CREATE TABLE
```sql
CREATE TABLE sqlite_db.tbl(id INTEGER, name VARCHAR);
```

###### INSERT INTO
```sql
INSERT INTO sqlite_db.tbl VALUES (42, 'DuckDB');
```

###### SELECT
```sql
SELECT * FROM sqlite_db.tbl;
┌───────┬─────────┐
│  id   │  name   │
│ int64 │ varchar │
├───────┼─────────┤
│    42 │ DuckDB  │
└───────┴─────────┘
```

###### COPY
```sql
COPY sqlite_db.tbl TO 'data.parquet';
COPY sqlite_db.tbl FROM 'data.parquet';
```

###### COPY FROM DATABASE
```sql
COPY FROM DATABASE sqlite_db TO duckdb_db;
COPY FROM DATABASE duckdb_db TO sqlite_db;
```

DuckDB copies the objects through the catalog of the target. When the target is a SQLite database, an object that SQLite cannot create (e.g. another schema, a sequence, a type, a macro, a view or index that SQLite cannot prepare, or a table with a `CHECK` constraint on a function SQLite does not have) is skipped, and a warning with SQLite's error is written to the DuckDB log. The `duckdb` shell prints the warnings, other clients can read them after `CALL enable_logging(level = 'warning')` with `FROM duckdb_logs()`. The rows of a skipped table are skipped too.

Compared to the extension built on DuckDB's internal C++ API:

* the statement fails, and copies nothing, when a column default cannot be bound in the target (e.g. `nextval` of a sequence that is skipped, or a function only SQLite has, like `julianday`)
* when the target is a DuckDB database, nothing is skipped: a view that only SQLite can run or an index on a function only SQLite has makes the statement fail, and copying only the data fails for a table that the target does not have
* a view that SQLite can prepare is copied even if SQLite cannot run it (e.g. one that uses a function only DuckDB has); a view that DuckDB cannot bind is copied to DuckDB as a query of the SQLite database with `sqlite_query`
* the SQL of the objects is not kept when copying from SQLite to SQLite, and collations, triggers, generated columns and comments are not reported when they are not copied

###### UPDATE
```sql
UPDATE sqlite_db.tbl SET name='Woohoo' WHERE id=42;
```

###### DELETE
```sql
DELETE FROM sqlite_db.tbl WHERE id=42;
```

###### ALTER TABLE
```sql
ALTER TABLE sqlite_db.tbl ADD COLUMN k INTEGER;
```

###### DROP TABLE
```sql
DROP TABLE sqlite_db.tbl;
```

###### CREATE VIEW
```sql
CREATE VIEW sqlite_db.v1 AS SELECT 42;
```

###### Transactions
```sql
CREATE TABLE sqlite_db.tmp(i INTEGER);
BEGIN;
INSERT INTO sqlite_db.tmp VALUES (42);
SELECT * FROM sqlite_db.tmp;
┌───────┐
│   i   │
│ int64 │
├───────┤
│    42 │
└───────┘
ROLLBACK;
SELECT * FROM sqlite_db.tmp;
┌────────┐
│   i    │
│ int64  │
├────────┤
│ 0 rows │
└────────┘
```

## Running Queries in SQLite

The `sqlite_query` table function runs a query directly in an attached SQLite database:

```sql
SELECT * FROM sqlite_query('sqlite_db', 'SELECT name, count(*) FROM tbl GROUP BY name');
```

Statements without a result (e.g. DDL) return the number of changed rows. The function accepts the following named parameters:

* `params` - a `STRUCT` of values for the `?` parameters of the query, e.g. `params = row(42, 'DuckDB')`
* `column_types` - the types of the result columns, e.g. `column_types = ['BIGINT', 'DATE']`. The values are converted to these types whatever SQLite type they are stored with (integers and floats are read as unix timestamps for `DATE` / `TIMESTAMP` and as seconds since midnight for `TIME`, like the table scan reads them). Without it, all result columns are `VARCHAR`. With `column_types`, the query is not prepared before it is executed, so the result columns are named `c0`, `c1`, ... (unless `column_names` are given), and errors in the query (or a wrong number of `column_types`) are only reported when it is executed.
* `column_names` - the names of the result columns when `column_types` are given, e.g. `column_names = ['id', 'day']`
* `preliminary_queries` - statements that are executed (in the same transaction) before the query
* `return_changed_rows` / `suppress_output` - report the number of changed rows like a DuckDB DML statement does / report no result, like a DDL statement
* `clear_catalog_cache` - remove the cached catalog entries of the transaction after executing the statement (e.g. after DDL)
* `modifies_database` - the query writes to the database (e.g. `INSERT ... RETURNING` with `column_types`). Statements are checked against the transaction like DuckDB statements (e.g. a read-only transaction cannot write)

`EXPLAIN` shows the SQL of the query.

## Remote Pushdown

With remote pushdown, queries and statements that only reference tables of a single attached SQLite database are executed in SQLite as a whole (instead of scanning the tables and executing the query in DuckDB), when every construct they use can be translated to SQLite SQL with the same semantics. This covers e.g. joins, aggregates, window functions (ranks, `count`, `min` / `max`, `lag` / `lead`), CTEs (also recursive ones), set operations, uncorrelated subqueries, some casts, divisions, math functions and `UPDATE` / `DELETE` / `INSERT` (including `RETURNING` and `ON CONFLICT` for tables with an `INTEGER PRIMARY KEY`).

Remote pushdown is disabled by default. It can be enabled for newly attached databases (the setting is read when the database is attached):

```sql
SET sqlite_enable_remote_pushdown = true;
ATTACH 'sakila.db' AS sakila (TYPE SQLITE);
```

`EXPLAIN` shows the generated SQL (`Sqlite Query`).

Queries that are plain scans of a single table are executed through the regular table scan, which reads the table in parallel (by ranges of the `rowid`) and pushes the filters into SQLite.

The translation takes the differences between DuckDB and SQLite into account: strings are compared byte-wise like DuckDB compares them, `a / b` is a floating point division, `NULLS LAST` is the default order, and a scalar subquery that returns more than one row raises an error. Where SQLite has no built-in function with the semantics of the DuckDB function, the query uses `duckdb_*` functions that the extension registers on the SQLite connections of databases attached with remote pushdown (e.g. for checked integer arithmetic, `sum`, `LIKE` and the math functions). They are not available to other SQLite clients.

The extension is built on DuckDB's stable C++ API (`duckdb_cpp.hpp`, on top of the V2 C API): an attached SQLite database is a virtual catalog. Compared to the extension built on DuckDB's internal C++ API, remote pushdown covers less:

* DDL statements (`CREATE TABLE ... AS`, `CREATE VIEW`, `DROP`, `ALTER TABLE`) and queries over views are executed by DuckDB
* correlated subqueries, quantified comparisons other than `= ANY`, casts other than between integers, floating point numbers and strings, and functions other than a set of comparisons, arithmetic, string, math and aggregate functions are evaluated by DuckDB, as are queries over columns whose values SQLite does not store in DuckDB's format (e.g. `DATE` and `TIME`)
* `ON CONFLICT` is pushed down only for `VALUES` with distinct constant keys of an `INTEGER PRIMARY KEY`
* window functions other than ranks, `count`, `min` / `max` and `lag` / `lead` (e.g. `sum` / `avg` `OVER`), `FILTER`, `count_if` / `bool_and` and other aggregates than `count`, `sum`, `avg`, `min` and `max`, date, time and blob constants, `round`, `log(b, x)`, `lower` / `upper`, regular expressions, `SEMI` / `ANTI` joins and references to aliases of the same select list are evaluated by DuckDB
* a set operation with an input that has its own `ORDER BY` or `LIMIT` is evaluated by DuckDB
* a query whose CTE reads a table with the name of the CTE (e.g. `WITH b AS (SELECT ... FROM db.b) ...`) currently raises a binder error with remote pushdown when it is not pushed down
* a `sum` of integers is a `HUGEINT` in DuckDB: comparisons, arithmetic, casts and `ORDER BY` of it (e.g. `HAVING sum(i) > 100`) are evaluated by DuckDB

A pushed down query is executed by SQLite, single-threaded. This is faster when SQLite can use indexes or when the query reduces the data a lot, but SQLite is not built for analytical queries over large tables, which is why remote pushdown is disabled by default.

Known differences to executing the query in DuckDB:

* SQLite has no NaN - DuckDB results that are NaN (e.g. `0 / 0`, `sqrt(-1)`) raise an error.
* Values whose storage class does not match the type of their column (e.g. the real `1.5` in an `INTEGER` column) raise an error in pushed down arithmetic, like the table scan rejects them.

Some error messages differ, as DuckDB checks e.g. `ALTER TABLE` and `UPDATE` itself.

## Building & Loading the Extension

>**Tip**:
>
>Before building, fetch submodules with `make pull`

To build, type
```
# to build with multiple cores, use `make GEN=ninja release`
make
```

To run, run the bundled `duckdb` shell:
```
 ./build/release/duckdb -unsigned
```

Then, load the SQLite extension like so:
```SQL
LOAD 'build/release/extension/sqlite_scanner/sqlite_scanner.duckdb_extension';
```
