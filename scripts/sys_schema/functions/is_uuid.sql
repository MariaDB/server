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

CREATE OR REPLACE DEFINER='mariadb.sys'@'localhost' FUNCTION is_uuid (
        in_uuid TEXT
    )
    RETURNS TINYINT
    COMMENT '
             Description
             -----------

             Checks whether a string is a valid UUID in text form.
             Accepts 32 hex digits, the 8-4-4-4-12 dashed form, or the
             dashed form inside curly braces.
             Compatible with the MySQL IS_UUID() function.

             Parameters
             -----------

             in_uuid (TEXT):
               The string to check.

             Returns
             -----------

             TINYINT: 1 if valid, 0 if not, NULL if in_uuid is NULL.

             Example
             -----------

             mariadb> SELECT sys.is_uuid(''6ccd780c-baba-1026-9564-5b8c656024db'') AS valid;
             +-------+
             | valid |
             +-------+
             |     1 |
             +-------+
             1 row in set (0.00 sec)
            '
    SQL SECURITY INVOKER
    DETERMINISTIC
    NO SQL
BEGIN
  -- 8-4-4-4-12 hex digits with dashes
  DECLARE v_dashed TEXT DEFAULT
    '[[:xdigit:]]{8}(-[[:xdigit:]]{4}){3}-[[:xdigit:]]{12}';

  IF in_uuid IS NULL THEN
    RETURN NULL;
  END IF;

  -- 32 hex digits, the dashed form, or the dashed form in braces.
  -- \A and \z, not ^ and $, so that extra lines are not accepted,
  -- whatever default_regex_flags is.
  RETURN in_uuid REGEXP
    CONCAT('\\A([[:xdigit:]]{32}|', v_dashed, '|[{]', v_dashed, '[}])\\z');
END$$

DELIMITER ;
