-- Copyright (C) 2026, MariaDB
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

CREATE OR REPLACE DEFINER='mariadb.sys'@'localhost' FUNCTION bin_to_uuid (
        in_bin BLOB,
        in_swap_flag INT DEFAULT 0
    )
    RETURNS UUID
    COMMENT '
             Description
             -----------

             Converts a 16 byte binary UUID to a value of the UUID data
             type. in_swap_flag undoes the swap done by
             sys.uuid_to_bin(..., 1).
             Compatible with the MySQL BIN_TO_UUID() function.

             Parameters
             -----------

             in_bin (BLOB):
               A 16 byte binary UUID.
             in_swap_flag (INT, default 0):
               0 to keep the byte order, non-zero to swap back.

             Returns
             -----------

             UUID, or NULL if in_bin is NULL. Values that the UUID data
             type does not accept (version 8 or higher with variant 0)
             give NULL and a warning, as CAST(... AS UUID) does.
             An error is raised if in_bin is not 16 bytes long.

             Example
             -----------

             mariadb> SELECT sys.bin_to_uuid(UNHEX(''1026BABA6CCD780C95645B8C656024DB''), 1) AS uuid;
             +--------------------------------------+
             | uuid                                 |
             +--------------------------------------+
             | 6ccd780c-baba-1026-9564-5b8c656024db |
             +--------------------------------------+
             1 row in set (0.00 sec)
            '
    SQL SECURITY INVOKER
    DETERMINISTIC
    NO SQL
BEGIN
  DECLARE v_hex CHAR(32);
  DECLARE v_msg TEXT;

  IF in_bin IS NULL THEN
    RETURN NULL;
  END IF;

  -- in_bin is a BLOB, not VARBINARY(16), so that longer values get here
  -- instead of being cut to 16 bytes when sql_mode is not strict.
  IF LENGTH(in_bin) <> 16 THEN
    SET v_msg = CONCAT('Incorrect string value: ''0x', LEFT(HEX(in_bin), 64),
                       ''' for function bin_to_uuid');
    SIGNAL SQLSTATE 'HY000' SET MYSQL_ERRNO = 1411, MESSAGE_TEXT = v_msg;
  END IF;

  SET v_hex = HEX(in_bin);

  IF in_swap_flag THEN
    SET v_hex = CONCAT(SUBSTR(v_hex, 9, 8), SUBSTR(v_hex, 5, 4),
                       SUBSTR(v_hex, 1, 4), SUBSTR(v_hex, 17));
  END IF;

  RETURN CAST(v_hex AS UUID);
END$$

DELIMITER ;
