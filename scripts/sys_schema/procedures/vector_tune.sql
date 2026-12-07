-- Copyright (c) 2026, MariaDB Foundation
-- SPDX-License-Identifier: GPL-2.0-only
--
-- This program is free software; you can redistribute it and/or modify
-- it under the terms of the GNU General Public License as published by
-- the Free Software Foundation; version 2 of the License.
--
-- This program is distributed in the hope that it will be useful,
-- but WITHOUT ANY WARRANTY; without even the implied warranty of
-- MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
-- GNU General Public License for more details.
--
-- You should have received a copy of the GNU General Public License
-- along with this program; if not, write to the Free Software
-- Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA

DELIMITER $$

CREATE OR REPLACE DEFINER='mariadb.sys'@'localhost' PROCEDURE vector_tune (
    IN in_data_schema VARCHAR(64), IN in_data_table VARCHAR(64), IN in_data_column VARCHAR(64),
    IN in_metric VARCHAR(16),
    IN in_query_schema VARCHAR(64) DEFAULT NULL, IN in_query_table VARCHAR(64) DEFAULT NULL,
    IN in_query_column VARCHAR(64) DEFAULT NULL, IN in_sample_pct DECIMAL(12,8) DEFAULT 100,
    IN in_m_list TEXT DEFAULT NULL, IN in_ef_list TEXT DEFAULT NULL,
    IN in_sample_queries INT DEFAULT 100, IN in_work_schema VARCHAR(64) DEFAULT NULL,
    IN in_explain BOOLEAN DEFAULT FALSE
)
    COMMENT '
        Description
        -----------

        Measure native vector search on an isolated copy. Each row reports M,
        ef_search, strict ID recall at K, index built_time and sequential qps.
        K is the smallest requested ef_search. Exact distance ties are broken
        by working-copy ID. Sampled queries remain eligible as neighbors.

        Parameters
        ----------

        in_data_schema, in_data_table, in_data_column identify a VECTOR column.
        in_metric is cosine or euclidean. Supply all three query identifiers
        for an external workload, or NULL to sample up to in_sample_queries.
        in_sample_pct is the Bernoulli inclusion percentage (default 100).
        in_m_list and in_ef_list are JSON arrays of distinct positive integers.
        in_work_schema must name an existing ordinary schema. in_explain emits
        a JSON plan for the first measured statement in each grid cell.

        Requires InnoDB. Use an idle autocommit session with EXECUTE on this procedure, SELECT
        on the input columns, CREATE TEMPORARY TABLES on sys, and CREATE,
        ALTER, DROP, INSERT and SELECT on the work schema. The regular graph
        and its DDL are visible under ordinary grants and may be replicated.
        A disconnect can leave a graph in the work schema. When writing to the
        binary log, use ROW or MIXED format.

        Example
        -------

        CALL sys.vector_tune(''catalog'', ''documents'', ''embedding'', ''cosine'',
                             NULL, NULL, NULL, 100, ''[4,8]'', ''[10,20]'', 100, ''scratch'');
        '
    SQL SECURITY INVOKER
    NOT DETERMINISTIC
    MODIFIES SQL DATA
BEGIN
    DECLARE v_work, v_src, v_col, v_qsrc, v_qcol, v_type, v_qtype, v_dist TEXT;
    DECLARE v_search, v_order, v_invalid TEXT;
    DECLARE v_created BOOL DEFAULT FALSE;
    DECLARE v_stage INT DEFAULT 0;
    DECLARE v_old_insert_id BIGINT UNSIGNED DEFAULT LAST_INSERT_ID();
    DECLARE v_old_ef INT DEFAULT @@session.mhnsw_ef_search;
    DECLARE v_k, v_min, v_max, v_unique INT;
    DECLARE v_n, v_nq, v_hits, v_overlap, v_us, v_sort_start, v_sort_end BIGINT;
    DECLARE v_start DATETIME(6);
    DECLARE v_elapsed BIGINT;
    DECLARE v_build TIME(6);
    DECLARE v_first BIGINT;
    DECLARE EXIT HANDLER FOR SQLEXCEPTION
    BEGIN
        IF @@session.mhnsw_ef_search <> v_old_ef THEN SET SESSION mhnsw_ef_search = v_old_ef; END IF;
        IF v_stage >= 4 THEN DROP TEMPORARY TABLE IF EXISTS tmp_mvt_report; END IF;
        IF v_stage >= 3 THEN DROP TEMPORARY TABLE IF EXISTS tmp_mvt_found; END IF;
        IF v_stage >= 2 THEN DROP TEMPORARY TABLE IF EXISTS tmp_mvt_truth; END IF;
        IF v_stage >= 1 THEN DROP TEMPORARY TABLE IF EXISTS tmp_mvt_query; END IF;
        IF v_created THEN EXECUTE IMMEDIATE CONCAT('DROP TABLE ', v_work); END IF;
        DO LAST_INSERT_ID(v_old_insert_id);
        RESIGNAL;
    END;

    IF @@in_transaction OR NOT @@autocommit THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Use an idle autocommit session; scratch DDL commits implicitly';
    END IF;
    -- Statement logging serializes bound binary vectors as text on replay.
    IF @@global.log_bin AND @@session.sql_log_bin AND @@session.binlog_format = 'STATEMENT' THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='vector_tune requires ROW or MIXED format when binary logging is active';
    END IF;
    SET v_dist = CASE LOWER(in_metric) WHEN 'cosine' THEN 'COSINE' WHEN 'euclidean' THEN 'EUCLIDEAN' END;
    IF v_dist IS NULL OR in_sample_pct IS NULL OR in_sample_pct <= 0 OR in_sample_pct > 100
       OR in_sample_queries IS NULL OR in_sample_queries < 1 OR in_explain IS NULL OR in_explain NOT IN (0,1) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Invalid distance, sample percentage, fallback query count or explain flag';
    END IF;
    IF (in_query_schema IS NULL) + (in_query_table IS NULL) + (in_query_column IS NULL) NOT IN (0,3) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Provide all three query identifiers, or omit all three';
    END IF;
    SET in_work_schema = COALESCE(in_work_schema, DATABASE());
    IF LOWER(in_work_schema) IN ('sys','mysql','information_schema','performance_schema') THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Specify an existing non-system work schema for the regular graph table';
    END IF;
    IF NOT EXISTS (SELECT 1 FROM information_schema.schemata WHERE BINARY schema_name = BINARY in_work_schema) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Unknown or inaccessible work schema';
    END IF;
    -- Do not shadow an input in the routine schema with one of our temporary tables.
    IF (in_data_schema=DATABASE() AND in_data_table IN ('tmp_mvt_query','tmp_mvt_truth','tmp_mvt_found','tmp_mvt_report'))
       OR (in_query_schema=DATABASE() AND in_query_table IN ('tmp_mvt_query','tmp_mvt_truth','tmp_mvt_found','tmp_mvt_report')) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Input name reserved by vector_tune';
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_type <> 'BASE TABLE' AND
        ((BINARY table_schema=BINARY in_data_schema AND BINARY table_name=BINARY in_data_table) OR
         (BINARY table_schema=BINARY in_query_schema AND BINARY table_name=BINARY in_query_table))) THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Inputs must be base tables without temporary shadows';
    END IF;
    SELECT MAX(column_type) INTO v_type FROM information_schema.columns
      WHERE BINARY table_schema=BINARY in_data_schema AND BINARY table_name=BINARY in_data_table
        AND column_name=in_data_column AND data_type='vector';
    IF v_type IS NULL OR v_type NOT REGEXP '^vector[(][0-9]+[)]$' THEN
        SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Expected a visible VECTOR source column';
    END IF;
    IF in_query_table IS NOT NULL THEN
        SELECT MAX(column_type) INTO v_qtype FROM information_schema.columns
          WHERE BINARY table_schema=BINARY in_query_schema AND BINARY table_name=BINARY in_query_table
            AND column_name=in_query_column AND data_type='vector';
        IF NOT (v_type <=> v_qtype) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Expected a visible query VECTOR column with matching dimensions';
        END IF;
    END IF;

    SET in_m_list=COALESCE(in_m_list,'[4,5,6,8,12,16,24,32,48]'),
        in_ef_list=COALESCE(in_ef_list,'[10,20,30,40]');
    -- Accept only canonical unsigned decimal integers. Validate before conversion.
    FOR cfg IN (SELECT in_m_list AS vals, 3 AS lo, 127 AS hi
                UNION ALL SELECT in_ef_list, 1, 10000) DO
        IF NOT JSON_VALID(cfg.vals) OR cfg.vals NOT REGEXP
           '^[[:space:]]*[[][[:space:]]*[1-9][0-9]{0,4}([[:space:]]*,[[:space:]]*[1-9][0-9]{0,4})*[[:space:]]*[]][[:space:]]*$' THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Parameter lists must be nonempty JSON arrays of positive integers';
        END IF;
        SELECT MIN(n),MAX(n),COUNT(DISTINCT n) INTO v_min,v_max,v_unique
          FROM JSON_TABLE(cfg.vals,'$[*]' COLUMNS(n INT PATH '$')) j;
        IF v_min < cfg.lo OR v_max > cfg.hi OR v_unique <> JSON_LENGTH(cfg.vals) THEN
            SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Duplicate or out-of-range candidate (M 3..127, ef 1..10000)';
        END IF;
    END FOR;
    SELECT MIN(n) INTO v_k FROM JSON_TABLE(in_ef_list,'$[*]' COLUMNS(n INT PATH '$')) j;

    SET v_src=CONCAT('`',REPLACE(in_data_schema,'`','``'),'`.`',REPLACE(in_data_table,'`','``'),'`'),
        v_col=CONCAT('`',REPLACE(in_data_column,'`','``'),'`'),
        v_qsrc=CONCAT('`',REPLACE(in_query_schema,'`','``'),'`.`',REPLACE(in_query_table,'`','``'),'`'),
        v_qcol=CONCAT('`',REPLACE(in_query_column,'`','``'),'`'),
        v_work=CONCAT('`',REPLACE(in_work_schema,'`','``'),'`.`mvt_',REPLACE(UUID(),'-',''),'`');

    CREATE TEMPORARY TABLE tmp_mvt_query(qid BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, v BLOB NOT NULL) ENGINE=InnoDB;
    SET v_stage=1;
    CREATE TEMPORARY TABLE tmp_mvt_truth(qid BIGINT UNSIGNED, id BIGINT UNSIGNED, PRIMARY KEY(qid,id)) ENGINE=InnoDB;
    SET v_stage=2;
    CREATE TEMPORARY TABLE tmp_mvt_found(id BIGINT UNSIGNED PRIMARY KEY) ENGINE=InnoDB;
    SET v_stage=3;
    CREATE TEMPORARY TABLE tmp_mvt_report(
        M INT, ef_search INT, recall DOUBLE, built_time TIME(6), qps DOUBLE, PRIMARY KEY(M,ef_search)
    ) ENGINE=InnoDB;
    SET v_stage=4;
    EXECUTE IMMEDIATE CONCAT('CREATE TABLE ',v_work,' (id BIGINT UNSIGNED AUTO_INCREMENT PRIMARY KEY, v ',
                             v_type,' NOT NULL) ENGINE=InnoDB');
    SET v_created=TRUE;
    EXECUTE IMMEDIATE CONCAT('INSERT INTO ',v_work,'(v) SELECT ',v_col,' FROM ',v_src,
                             ' WHERE ',v_col,' IS NOT NULL AND (? = 100 OR RAND() < ? / 100)')
      USING in_sample_pct,in_sample_pct;
    SET v_n=ROW_COUNT();
    IF v_n < v_k THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Fewer sampled source vectors than K'; END IF;
    IF in_query_table IS NULL THEN
        EXECUTE IMMEDIATE CONCAT('INSERT INTO tmp_mvt_query(v) SELECT v FROM ',v_work,' ORDER BY RAND() LIMIT ?')
          USING in_sample_queries;
    ELSE
        EXECUTE IMMEDIATE CONCAT('INSERT INTO tmp_mvt_query(v) SELECT ',v_qcol,' FROM ',v_qsrc,' WHERE ',v_qcol,' IS NOT NULL');
    END IF;
    SELECT COUNT(*),MIN(qid) INTO v_nq,v_first FROM tmp_mvt_query;
    IF v_nq=0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Empty query workload'; END IF;

    -- Inspect the copied inputs once, outside the measurements.
    SET v_invalid=CONCAT('VEC_ToText(v) REGEXP ''(?i)nan|inf''',
                         IF(v_dist='COSINE',' OR HEX(v) REGEXP ''^(?:000000[08]0)++$''',''));
    EXECUTE IMMEDIATE CONCAT('INSERT INTO tmp_mvt_found SELECT 0 WHERE EXISTS (SELECT 1 FROM ',v_work,
        ' WHERE ',v_invalid,') OR EXISTS (SELECT 1 FROM tmp_mvt_query WHERE ',v_invalid,')');
    IF ROW_COUNT()>0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Non-finite vector or zero-length cosine operand'; END IF;

    SET v_order=CONCAT(' ORDER BY VEC_DISTANCE_',v_dist,'(v,?)');
    FOR q IN (SELECT qid,v FROM tmp_mvt_query) DO
        EXECUTE IMMEDIATE CONCAT('INSERT INTO tmp_mvt_truth SELECT ?, n.id FROM (SELECT id FROM ',v_work,v_order,', id LIMIT ?) n')
          USING q.qid,q.v,v_k;
    END FOR;

    SET v_search=CONCAT('INSERT INTO tmp_mvt_found SELECT id FROM ',v_work,' FORCE INDEX (mvt_ann)',v_order,' LIMIT ?');
    FOR degree IN (SELECT n FROM JSON_TABLE(in_m_list,'$[*]' COLUMNS(n INT PATH '$')) j) DO
        SET v_start=SYSDATE(6);
        EXECUTE IMMEDIATE CONCAT('ALTER TABLE ',v_work,' ADD VECTOR INDEX mvt_ann(v) M=',degree.n,' DISTANCE=',v_dist);
        SET v_build=TIMEDIFF(SYSDATE(6),v_start);
        IF v_build <= 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Build clock did not advance'; END IF;
        FOR width IN (SELECT n FROM JSON_TABLE(in_ef_list,'$[*]' COLUMNS(n INT PATH '$')) j) DO
            SET SESSION mhnsw_ef_search=width.n;
            SET v_hits=0, v_us=0;
            FOR q IN (SELECT qid,v FROM tmp_mvt_query) DO
                IF q.qid=v_first AND in_explain THEN
                    EXECUTE IMMEDIATE CONCAT('EXPLAIN FORMAT=JSON ',v_search) USING q.v,v_k;
                END IF;
                SET STATEMENT sql_safe_updates=0 FOR DELETE FROM tmp_mvt_found;
                SELECT variable_value INTO v_sort_start FROM information_schema.session_status WHERE variable_name='SORT_ROWS';
                SET v_start=SYSDATE(6);
                EXECUTE IMMEDIATE v_search USING q.v,v_k;
                SET v_elapsed=TIMESTAMPDIFF(MICROSECOND,v_start,SYSDATE(6));
                IF v_elapsed <= 0 THEN SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Search clock did not advance'; END IF;
                SET v_us=v_us+v_elapsed;
                SELECT variable_value INTO v_sort_end FROM information_schema.session_status WHERE variable_name='SORT_ROWS';
                -- A filesort is the alternative path for this unfiltered distance expression.
                IF v_sort_end <> v_sort_start THEN
                    SIGNAL SQLSTATE '45000' SET MESSAGE_TEXT='Measured nearest-neighbor statement used filesort; check the vector index plan';
                END IF;
                SELECT COUNT(*) INTO v_overlap FROM tmp_mvt_found f JOIN tmp_mvt_truth t ON t.qid=q.qid AND t.id=f.id;
                SET v_hits=v_hits+v_overlap;
            END FOR;
            INSERT INTO tmp_mvt_report VALUES (degree.n,width.n,1e0*v_hits/v_nq/v_k,v_build,1e6*v_nq/v_us);
        END FOR;
        EXECUTE IMMEDIATE CONCAT('ALTER TABLE ',v_work,' DROP INDEX mvt_ann');
    END FOR;

    SET SESSION mhnsw_ef_search=v_old_ef;
    EXECUTE IMMEDIATE CONCAT('DROP TABLE ',v_work);
    SET v_created=FALSE;
    DROP TEMPORARY TABLE tmp_mvt_found,tmp_mvt_truth,tmp_mvt_query;
    DO LAST_INSERT_ID(v_old_insert_id);
    SELECT M,ef_search,recall,built_time,qps FROM tmp_mvt_report ORDER BY M,ef_search;
    DROP TEMPORARY TABLE tmp_mvt_report;
END$$

DELIMITER ;
