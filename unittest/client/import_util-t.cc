/* Copyright (c) 2024, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335  USA
 */

#include "my_config.h"
#include "import_util.h"

#include <tap.h>
#include <string>

inline bool operator==(const KeyDefinition &lhs, const KeyDefinition &rhs)
{
  return lhs.definition == rhs.definition && lhs.name == rhs.name;
}

/*
  Test parsing of CREATE TABLE in mariadb-import utility
*/
static void test_ddl_parser()
{
  std::string script= R"(
     -- Some SQL script
 CREATE TABLE `book` (
  `id` mediumint(8) unsigned NOT NULL AUTO_INCREMENT,
  `title` varchar(200) NOT NULL,
  `author_id` smallint(5) unsigned NOT NULL,
  `publisher_id` smallint(5) unsigned NOT NULL,
  `excerpt` text,
  PRIMARY KEY (`id`),
  KEY `fk_book_author` (`author_id`),
  KEY `fk_book_publisher` (`publisher_id`),
  UNIQUE KEY `title_author` (`title`,`author`),
  FULLTEXT KEY `excerpt` (`excerpt`),
  CONSTRAINT `fk_book_author` FOREIGN KEY (`author_id`) REFERENCES `author` (`id`) ON DELETE CASCADE
  CONSTRAINT `fk_book_publisher` FOREIGN KEY (`publisher_id`) REFERENCES `publisher` (`id`) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_uca1400_ai_ci;
)";

  auto create_table_stmt= extract_first_create_table(script);
  ok(!create_table_stmt.empty(), "CREATE TABLE statement found");

  TableDDLInfo ddl_info(create_table_stmt);

  const std::string& table_name= ddl_info.table_name;
  const std::string& storage_engine= ddl_info.storage_engine;

  ok(table_name == "`book`", "Table name is OK");
  ok(storage_engine == "InnoDB", "Storage engine is OK");
  ok(ddl_info.primary_key == KeyDefinition{"PRIMARY KEY (`id`)", "PRIMARY"},
     "Primary key def is OK");

  ok(ddl_info.secondary_indexes.size() == 4, "Secondary index size is OK");
  const auto &sec_indexes= ddl_info.secondary_indexes;
  ok(sec_indexes[0] == KeyDefinition{"KEY `fk_book_author` (`author_id`)","`fk_book_author`"},
         "First key is OK");
  ok(sec_indexes[1] ==
         KeyDefinition{"KEY `fk_book_publisher` (`publisher_id`)",
                       "`fk_book_publisher`"},
     "Second key is OK");

  ok(ddl_info.constraints.size() == 2, "Constraints size correct");
  ok(ddl_info.constraints[0] ==
     KeyDefinition{"CONSTRAINT `fk_book_author` FOREIGN KEY (`author_id`) REFERENCES "
     "`author` (`id`) ON DELETE CASCADE","`fk_book_author`"},
     "First constraint OK");

  std::string drop_constraints= ddl_info.drop_constraints_sql();
  ok(drop_constraints ==
     "ALTER TABLE `book` DROP CONSTRAINT `fk_book_author`, DROP CONSTRAINT `fk_book_publisher`",
     "Drop constraints SQL is \"%s\"", drop_constraints.c_str());
  std::string add_constraints= ddl_info.add_constraints_sql();
  ok(add_constraints ==
      "ALTER TABLE `book` ADD CONSTRAINT `fk_book_author` FOREIGN KEY (`author_id`) "
      "REFERENCES `author` (`id`) ON DELETE CASCADE, "
      "ADD CONSTRAINT `fk_book_publisher` FOREIGN KEY (`publisher_id`) "
      "REFERENCES `publisher` (`id`) ON DELETE CASCADE",
    "Add constraints SQL is \"%s\"",add_constraints.c_str());

  std::string drop_secondary_indexes=
      ddl_info.drop_secondary_indexes_sql();
  ok(drop_secondary_indexes ==
     "ALTER TABLE `book` "
      "DROP INDEX `fk_book_author`, "
      "DROP INDEX `fk_book_publisher`, "
      "DROP INDEX `title_author`, "
      "DROP INDEX `excerpt`",
     "Drop secondary indexes SQL is \"%s\"", drop_secondary_indexes.c_str());
  std::string add_secondary_indexes=
      ddl_info.add_secondary_indexes_sql();
  ok(add_secondary_indexes ==
     "ALTER TABLE `book` ADD KEY `fk_book_author` (`author_id`), "
     "ADD KEY `fk_book_publisher` (`publisher_id`), "
     "ADD UNIQUE KEY `title_author` (`title`,`author`), "
     "ADD FULLTEXT KEY `excerpt` (`excerpt`)",
     "Add secondary indexes SQL is \"%s\"", add_secondary_indexes.c_str());
}

/*
 For Innodb table without PK, and but with Unique key
 (which is used for clustering, instead of PK)
 this key will not be added and dropped by
 the import utility
*/
static void innodb_non_pk_clustering_key()
{
  auto create_table_stmt= R"(
  CREATE TABLE `book` (
  `id` mediumint(8),
  `uniq` varchar(200),
   UNIQUE KEY `id` (`id`),
   UNIQUE KEY `uniq` (`uniq`),
   KEY `id_uniq` (`id`,`uniq`)
  ) ENGINE=InnoDB;
 )";
  TableDDLInfo ddl_info(create_table_stmt);
  ok(ddl_info.non_pk_clustering_key_name == "`id`",
     "Non-PK clustering key is %s",
     ddl_info.non_pk_clustering_key_name.c_str());
  ok(ddl_info.primary_key.definition.empty(),
     "Primary key is %s", ddl_info.primary_key.definition.c_str());
  ok(ddl_info.secondary_indexes.size() == 3,
     "Secondary indexes size is %zu",
     ddl_info.secondary_indexes.size());
  ok(!ddl_info.add_secondary_indexes_sql().empty(),
     "Some secondary indexes to add");
  ok(!ddl_info.drop_secondary_indexes_sql().empty(),
     "Some secondary indexes to drop");
}

/*
  Text inside quoted identifiers and strings must not be taken
  for a key, a constraint or the storage engine
*/
static void quoted_text_is_ignored()
{
  auto create_table_stmt= R"(
CREATE TABLE `t1` (
  `a` int(11) DEFAULT NULL COMMENT 'ENGINE=MyISAM',
  `x
  CONSTRAINT `` CHECK (1)` int(11) DEFAULT NULL,
  `y
  KEY ` int(11) DEFAULT NULL COMMENT 'z` w',
  KEY `k
k` (`a`),
  CONSTRAINT `c
c` CHECK (`a` <> 'u\nv')
) ENGINE=InnoDB;
)";
  TableDDLInfo ddl_info(create_table_stmt);
  ok(ddl_info.storage_engine == "InnoDB", "Storage engine is %s",
     ddl_info.storage_engine.c_str());
  ok(ddl_info.constraints.size() == 1, "Constraints size is %zu",
     ddl_info.constraints.size());
  ok(ddl_info.constraints.size() == 1 &&
     ddl_info.constraints[0] ==
     KeyDefinition{"CONSTRAINT `c\nc` CHECK (`a` <> 'u\\nv')", "`c\nc`"},
     "Constraint with a line feed in its name is OK");
  ok(ddl_info.secondary_indexes.size() == 1, "Secondary indexes size is %zu",
     ddl_info.secondary_indexes.size());
  ok(ddl_info.secondary_indexes.size() == 1 &&
     ddl_info.secondary_indexes[0] == KeyDefinition{"KEY `k\nk` (`a`)", "`k\nk`"},
     "Key with a line feed in its name is OK");
}

/*
  The parser gets the whole .sql file of the dump. A quote in
  a comment, like the one in the database name of the header, must not
  change what is taken for quoted text.
*/
static void whole_dump_file()
{
  auto script= R"(/*M!999999\- enable the sandbox mode */
-- MariaDB dump 10.20-11.8.11-MariaDB, for Linux (x86_64)
--
-- Host: localhost    Database: khaled's
-- ------------------------------------------------------
/*!40101 SET NAMES utf8mb4 */;
# a ` in a comment
/* a " in a comment */
DROP TABLE IF EXISTS `t1`;
CREATE TABLE `t1` (
  `id` int(11) NOT NULL,
  `a` int(11) DEFAULT NULL COMMENT 'it''s a\'b',
  "q""q" int(11) DEFAULT NULL,
  PRIMARY KEY (`id`),
  KEY `ka` (`a`),
  CONSTRAINT `ck` CHECK (`a` > 0)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_uca1400_ai_ci;
)";
  TableDDLInfo ddl_info(script);
  ok(ddl_info.table_name == "`t1`", "Table name is %s",
     ddl_info.table_name.c_str());
  ok(ddl_info.storage_engine == "InnoDB", "Storage engine is %s",
     ddl_info.storage_engine.c_str());
  ok(ddl_info.primary_key.definition == "PRIMARY KEY (`id`)",
     "Primary key is %s", ddl_info.primary_key.definition.c_str());
  ok(ddl_info.constraints.size() == 1 &&
     ddl_info.constraints[0] ==
     KeyDefinition{"CONSTRAINT `ck` CHECK (`a` > 0)", "`ck`"},
     "Constraint is OK");
  ok(ddl_info.secondary_indexes.size() == 1 &&
     ddl_info.secondary_indexes[0] == KeyDefinition{"KEY `ka` (`a`)", "`ka`"},
     "Key is OK");
}

/*
  Quotes are read like the server reads them, for the sql_mode the text
  is run in: a quote that closes for us and not for the server hides
  text from the patterns.
*/
static void mask_follows_the_server()
{
  MaskOptions plain, nbe, ansi, mssql;
  nbe.no_backslash_escapes= true;
  ansi.ansi_quotes= true;
  mssql.mssql= true;

  ok(mask_non_code("a 'x\ny' b", plain) == "a 'xxx' b",
     "A line feed in a string is masked");
  ok(mask_non_code("/* a\nb */", plain) == "xxxx\nxxxx",
     "A line feed in a comment is kept");
  ok(mask_non_code(R"X('a\)X", plain) == "'xx",
     "A backslash at the end of the text is OK");
  ok(mask_non_code(R"X(a "x\"y;;z" b)X", plain) == R"X(a "xxxxxxx" b)X",
     "A backslash escapes in a double quoted string");
  ok(mask_non_code(R"X(a "x\"y;;z" b)X", ansi) == R"X(a "xx"y;;z"xx)X",
     "A backslash does not escape in a double quoted identifier");
  ok(mask_non_code(R"X(@a= '\', @b= ';;')X", nbe) ==
     R"X(@a= 'x', @b= 'xx')X",
     "A backslash does not escape with NO_BACKSLASH_ESCAPES");
  ok(mask_non_code(R"X(@a= '\', @b= ';;')X", plain) == R"X(@a= 'xxxxxxxx';;')X",
     "A backslash escapes without NO_BACKSLASH_ESCAPES");
  ok(mask_non_code("a --\x7f' b\nc", plain) == "a xxxxxx\nc",
     "A control character after -- starts a comment");
  ok(mask_non_code("a --x' b'", plain) == "a --x'xx'",
     "A letter after -- does not start a comment");
  ok(mask_non_code("x [it's;;] y", mssql) == "x [xxxxxx] y",
     "A bracket quotes an identifier in MSSQL");
  ok(mask_non_code("[a]]'b] z", mssql) == "[xxxxx] z",
     "A doubled closing bracket does not close");
  ok(mask_non_code(R"X([a\] 'q')X", mssql) == "[xx] 'x'",
     "A backslash does not escape in a bracket identifier");
  ok(mask_non_code("x [it's] y", plain) == "x [it'xxxx",
     "A bracket is not a quote without MSSQL");
  ok(mask_non_code(R"X(x [a] "b\"c" y)X", mssql) == R"X(x [x] "xx"c"xx)X",
     "MSSQL implies ANSI_QUOTES");
  ok(mask_non_code("x [abc", mssql) == "x [xxx",
     "A bracket that is not closed runs to the end");
  ok(mask_non_code("a --", plain) == "a xx",
     "A -- at the end of the text is a comment");
  ok(mask_non_code(R"X("a\" b)X", dump_mask_options()) == R"X("xx" b)X",
     "A dump is read with ANSI_QUOTES");
}

/*
  A view has no keys or constraints. In sjis the last byte of 81 60 is a
  backtick, which a mask that reads byte by byte takes with the closing one
  for a doubled backtick, so the name runs on. With --skip-quote-names a
  name is not quoted, so CREATE in it does not count, as it does not start
  a line. Only the first line that starts with CREATE counts.
*/
static void views()
{
  auto table= "DROP TABLE IF EXISTS CREATEVIEW;\n"
              "CREATE TABLE CREATEVIEW (\n"
              "  a int(11) DEFAULT NULL,\n"
              "  CONSTRAINT c CHECK (a > 0)\n"
              ") ENGINE=InnoDB;\n";
  TableDDLInfo t(table);
  /* Only that it is read as a table: an unquoted name is not parsed right */
  ok(!t.table_name.empty(), "Table CREATEVIEW is not a view");

  auto later= "CREATE TABLE `t` (\n"
              "  `a` int(11) DEFAULT NULL,\n"
              "  CONSTRAINT `c` CHECK (`a` > 0)\n"
              ");\n"
              "CREATE VIEW `v` AS select 1;\n";
  TableDDLInfo l(later);
  ok(l.table_name == "`t`" && l.constraints.size() == 1,
     "A later CREATE VIEW line does not count");

  auto view= "/*!50001 DROP VIEW IF EXISTS CREATE1*/;\n"
             "/*!50001 SET character_set_client      = sjis */;\n"
             "/*!50001 CREATE ALGORITHM=UNDEFINED */\n"
             "/*!50013 DEFINER=`root`@`localhost` SQL SECURITY DEFINER */\n"
             "/*!50001 VIEW CREATE1 AS select a AS `\x81\x60`,"
             "b AS `x\n  CONSTRAINT c CHECK (1)\ny` from t */;\n";
  TableDDLInfo v(view);
  ok(v.table_name.empty() && v.constraints.empty(),
     "View with ALGORITHM has no constraints");

  auto plain= "/*!50001 DROP VIEW IF EXISTS `v`*/;\n"
              "/*!50001 CREATE VIEW `v` AS select a AS `\x81\x60`,"
              "b AS `x\n  CONSTRAINT c CHECK (1)\ny` from t */;\n";
  TableDDLInfo p(plain);
  ok(p.table_name.empty() && p.constraints.empty(),
     "View without ALGORITHM has no constraints");
}

int main()
{
  plan(49);
  diag("Testing DDL parser");

  test_ddl_parser();
  innodb_non_pk_clustering_key();
  quoted_text_is_ignored();
  whole_dump_file();
  mask_follows_the_server();
  views();
  return exit_status();
}
