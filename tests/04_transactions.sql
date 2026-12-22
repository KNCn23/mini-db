CREATE TABLE t (id INT PRIMARY KEY, s TEXT);
BEGIN;
INSERT INTO t VALUES (1, 'one');
SELECT COUNT(*) FROM t;
ROLLBACK;
SELECT COUNT(*) FROM t;
BEGIN TRANSACTION;
INSERT INTO t VALUES (1, 'one'), (2, 'two');
INSERT INTO t VALUES (3, 'three'), (1, 'again');  -- fails alone, the transaction goes on
INSERT INTO t VALUES (4, 'four');
SELECT * FROM t;
commit;
-- tables come and go with their transaction
BEGIN;
CREATE TABLE u (x INT);
INSERT INTO u VALUES (7);
SELECT * FROM u;
ROLLBACK;
SELECT * FROM u;
BEGIN;
CREATE TABLE u (y TEXT);
CREATE TABLE u (y TEXT);
INSERT INTO u VALUES ('kept');
COMMIT;
SELECT * FROM u;
COMMIT;
ROLLBACK;
BEGIN;
BEGIN;
EXPLAIN COMMIT;
INSERT INTO t VALUES (5, 'open at the end');
.check
