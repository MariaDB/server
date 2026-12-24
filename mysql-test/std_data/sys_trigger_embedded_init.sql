DROP DATABASE IF EXISTS sys_trg_embedded;
CREATE DATABASE sys_trg_embedded;
CREATE TABLE sys_trg_embedded.t1 (a VARCHAR(100));
CREATE DEFINER=root@localhost TRIGGER sys_trg_embedded.trg_startup
  AFTER STARTUP INSERT INTO sys_trg_embedded.t1 VALUES ('Startup');
