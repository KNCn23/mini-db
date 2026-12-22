CREATE TABLE t (id INT PRIMARY KEY, n INT, s TEXT);
INSERT INTO t VALUES (1,10,'a'),(2,20,'b'),(3,30,'c'),(4,40,'d'),(5,50,'e');
DELETE FROM t WHERE id = 2 OR n > 40;
DELETE FROM t WHERE id = 99;
SELECT * FROM t;
UPDATE t SET n = 0, s = 'a longer text' WHERE id >= 3;
UPDATE t SET n = id WHERE id = 1;
SELECT * FROM t;
-- the old values count on the right-hand side
CREATE TABLE p (a INT, b INT);
INSERT INTO p VALUES (1, 2), (3, 4);
UPDATE p SET a = b, b = a;
SELECT * FROM p;
-- moving primary keys: the result does not depend on the order of the rows
CREATE TABLE m (id INT PRIMARY KEY, other INT);
INSERT INTO m VALUES (1, 2), (2, 3), (3, 1);
UPDATE m SET id = other;
SELECT * FROM m;
UPDATE m SET id = 7;
UPDATE m SET id = 2 WHERE id = 1;
SELECT * FROM m;
EXPLAIN DELETE FROM t WHERE id < 3;
EXPLAIN UPDATE t SET n = 1 WHERE n = 2;
UPDATE t SET n = 'x';
UPDATE t SET n = s;
UPDATE t SET nope = 1;
UPDATE t SET n = 1, n = 2;
UPDATE t SET n 1;
DELETE t;
DELETE FROM t WHERE nope = 1;
BEGIN;
DELETE FROM t;
SELECT COUNT(*) FROM t;
INSERT INTO t VALUES (1, 1, 'new');
ROLLBACK;
SELECT id FROM t;
DELETE FROM t;
SELECT * FROM t;
.check
