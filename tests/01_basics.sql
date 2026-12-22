-- creating, inserting, selecting; keywords and names ignore case
CREATE TABLE Users (id INT PRIMARY KEY, name TEXT, age INT);
INSERT INTO users VALUES (3, 'Deniz', 31), (1, 'Ada', 36);
insert into USERS values (2, 'O''Neil; -- not a comment', -5);
SELECT * FROM users;
SELECT age, NAME FROM users;
SELECT count(*) FROM users;
SELECT * FROM users LIMIT 1;
SELECT * FROM users LIMIT 0;
CREATE TABLE log (msg TEXT);  -- no primary key: insertion order
INSERT INTO log VALUES ('b'), ('a'), (''), ('ç');
SELECT * FROM log;
.tables
.schema
.check
