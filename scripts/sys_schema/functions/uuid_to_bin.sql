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

CREATE OR REPLACE DEFINER='mariadb.sys'@'localhost' FUNCTION uuid_to_bin (
        in_uuid TEXT,
        in_swap_flag INT DEFAULT 0
    )
    RETURNS BINARY(16)
    COMMENT '
             Description
             -----------

             Converts a UUID in text form to a 16 byte binary string.
             If in_swap_flag is non-zero, the time-low and time-high parts
             are swapped, so that time-based UUIDs sort in creation order.
             Compatible with the MySQL UUID_TO_BIN() function.

             Parameters
             -----------

             in_uuid (TEXT):
               A UUID in any form accepted by sys.is_uuid().
             in_swap_flag (INT, default 0):
               0 to keep the byte order, non-zero to swap.

             Returns
             -----------

             BINARY(16), or NULL if in_uuid is NULL.
             An error is raised if in_uuid is not a valid UUID.

             Example
             -----------

             mariadb> SELECT HEX(sys.uuid_to_bin(''6ccd780c-baba-1026-9564-5b8c656024db'', 1)) AS bin;
             +----------------------------------+
             | bin                              |
             +----------------------------------+
             | 1026BABA6CCD780C95645B8C656024DB |
             +----------------------------------+
             1 row in set (0.00 sec)
            '
    SQL SECURITY INVOKER
    DETERMINISTIC
    NO SQL
BEGIN
  DECLARE v_hex CHAR(32);
  DECLARE v_msg TEXT;

  IF in_uuid IS NULL THEN
    RETURN NULL;
  END IF;

  IF NOT sys.is_uuid(in_uuid) THEN
    SET v_msg = CONCAT('Incorrect string value: ''', LEFT(in_uuid, 64),
                       ''' for function uuid_to_bin');
    SIGNAL SQLSTATE 'HY000' SET MYSQL_ERRNO = 1411, MESSAGE_TEXT = v_msg;
  END IF;

  SET v_hex = REPLACE(REPLACE(REPLACE(in_uuid, '-', ''), '{', ''), '}', '');

  IF in_swap_flag THEN
    SET v_hex = CONCAT(SUBSTR(v_hex, 13, 4), SUBSTR(v_hex, 9, 4),
                       SUBSTR(v_hex, 1, 8), SUBSTR(v_hex, 17));
  END IF;

  RETURN UNHEX(v_hex);
END$$

DELIMITER ;
