/*M!999999\- enable the sandbox mode */ 
-- MariaDB dump 10.20-13.3.0-MariaDB, for Linux (x86_64)
--
-- Host: localhost    Database: cap
-- ------------------------------------------------------
-- Server version	26.7.0

SET @OLD_CHARACTER_SET_CLIENT=@@CHARACTER_SET_CLIENT;
SET @OLD_CHARACTER_SET_RESULTS=@@CHARACTER_SET_RESULTS;
SET @OLD_COLLATION_CONNECTION=@@COLLATION_CONNECTION;
SET NAMES utf8mb4;
SET @OLD_TIME_ZONE=@@TIME_ZONE;
SET TIME_ZONE='+00:00';
SET @OLD_UNIQUE_CHECKS=@@UNIQUE_CHECKS, UNIQUE_CHECKS=0;
SET @OLD_FOREIGN_KEY_CHECKS=@@FOREIGN_KEY_CHECKS, FOREIGN_KEY_CHECKS=0;
SET @OLD_SQL_MODE=@@SQL_MODE, SQL_MODE='NO_AUTO_VALUE_ON_ZERO';
/*M!100616 SET @OLD_NOTE_VERBOSITY=@@NOTE_VERBOSITY, NOTE_VERBOSITY=0 */;

--
-- Table structure for table `g`
--

DROP TABLE IF EXISTS `g`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `g` (
  `my_row_id` bigint unsigned NOT NULL AUTO_INCREMENT INVISIBLE,
  `a` int DEFAULT NULL,
  PRIMARY KEY (`my_row_id`)
) ENGINE=InnoDB AUTO_INCREMENT=3 DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `g`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `g` WRITE;
ALTER TABLE `g` DISABLE KEYS;
INSERT INTO `g` (`my_row_id`, `a`) VALUES (1,10),
(2,20);
ALTER TABLE `g` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `iv`
--

DROP TABLE IF EXISTS `iv`;
# WARNING: column `b` of table `iv` is visible: an invisible NOT NULL column needs a DEFAULT in MariaDB
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `iv` (
  `id` int NOT NULL,
  `a` int DEFAULT NULL INVISIBLE,
  `b` int NOT NULL,
  `c` int NOT NULL DEFAULT '3' INVISIBLE,
  `d` varchar(10) DEFAULT NULL INVISIBLE COMMENT 'x, INVISIBLE',
  `e` int GENERATED ALWAYS AS ((`id` + 1)) VIRTUAL INVISIBLE,
  PRIMARY KEY (`id`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `iv`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `iv` WRITE;
ALTER TABLE `iv` DISABLE KEYS;
INSERT INTO `iv` (`id`, `a`, `b`, `c`, `d`) VALUES (1,11,12,13,'d1'),
(2,21,22,23,'d2');
ALTER TABLE `iv` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `ix`
--

DROP TABLE IF EXISTS `ix`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `ix` (
  `a` int DEFAULT NULL,
  `b` int DEFAULT NULL,
  `k,y` int DEFAULT NULL,
  UNIQUE KEY `i2` (`b`) COMMENT 'c' IGNORED,
  KEY `i1` (`a`) IGNORED,
  KEY `i3` (`k,y`) COMMENT 'INVISIBLE'
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `ix`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `ix` WRITE;
ALTER TABLE `ix` DISABLE KEYS;
INSERT INTO `ix` VALUES
(1,2,3),
(4,5,6);
ALTER TABLE `ix` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `ixf`
--

DROP TABLE IF EXISTS `ixf`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `ixf` (
  `a` int DEFAULT NULL,
  `t` text,
  `p` point REF_SYSTEM_ID=0 NOT NULL,
  SPATIAL KEY `sp` (`p`) IGNORED,
  FULLTEXT KEY `ft` (`t`) IGNORED
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `ixf`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `ixf` WRITE;
ALTER TABLE `ixf` DISABLE KEYS;
INSERT INTO `ixf` VALUES
(1,'x',0x000000000101000000000000000000F03F0000000000000040);
ALTER TABLE `ixf` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `sr`
--

DROP TABLE IF EXISTS `sr`;
# WARNING: SRID 4326 of column `p` of table `sr` is latitude first in MySQL: ST_X(), ST_Y() and WKT give its coordinates the other way round in MariaDB
# WARNING: SRID 4326 of column `r` of table `sr` is latitude first in MySQL: ST_X(), ST_Y() and WKT give its coordinates the other way round in MariaDB
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `sr` (
  `id` int NOT NULL,
  `p` point REF_SYSTEM_ID=4326 NOT NULL,
  `q` geometry REF_SYSTEM_ID=0 DEFAULT NULL,
  `r` point REF_SYSTEM_ID=4326 DEFAULT NULL COMMENT 'p',
  PRIMARY KEY (`id`),
  SPATIAL KEY `p` (`p`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `sr`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `sr` WRITE;
ALTER TABLE `sr` DISABLE KEYS;
INSERT INTO `sr` VALUES
(1,0xE6100000010100000000000000000034400000000000002440,0x000000000101000000000000000000F03F0000000000000040,NULL);
ALTER TABLE `sr` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `gc`
--

DROP TABLE IF EXISTS `gc`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `gc` (
  `g` geometrycollection DEFAULT NULL,
  `h` geometrycollection REF_SYSTEM_ID=0 NOT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `gc`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `gc` WRITE;
ALTER TABLE `gc` DISABLE KEYS;
INSERT INTO `gc` VALUES
(0x000000000107000000010000000101000000000000000000F03F0000000000000040,0x00000000010700000001000000010100000000000000000008400000000000001040);
ALTER TABLE `gc` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `ng`
--

DROP TABLE IF EXISTS `ng`;
# WARNING: parser ngram of FULLTEXT index `ft` of table `ng` dropped: MariaDB has no such parser
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `ng` (
  `id` int NOT NULL,
  `t` text,
  PRIMARY KEY (`id`),
  FULLTEXT KEY `ft` (`t`)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `ng`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `ng` WRITE;
ALTER TABLE `ng` DISABLE KEYS;
INSERT INTO `ng` VALUES
(1,'abc def');
ALTER TABLE `ng` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `ax`
--

DROP TABLE IF EXISTS `ax`;
# WARNING: SRID 4269 of column `p` of table `ax` is latitude first in MySQL: ST_X(), ST_Y() and WKT give its coordinates the other way round in MariaDB
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `ax` (
  `p` point REF_SYSTEM_ID=4269 DEFAULT NULL,
  `q` point REF_SYSTEM_ID=3857 DEFAULT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `ax`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `ax` WRITE;
ALTER TABLE `ax` DISABLE KEYS;
INSERT INTO `ax` VALUES
(0xAD100000010100000000000000000034400000000000002440,0x110F0000010100000000000000000024400000000000003440);
ALTER TABLE `ax` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `rf`
--

DROP TABLE IF EXISTS `rf`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `rf` (
  `d` datetime DEFAULT NULL,
  `src` varchar(30) DEFAULT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `rf`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `rf` WRITE;
ALTER TABLE `rf` DISABLE KEYS;
ALTER TABLE `rf` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;
SET @saved_cs_client      = @@character_set_client;
SET @saved_cs_results     = @@character_set_results;
SET @saved_col_connection = @@collation_connection;
SET character_set_client  = utf8mb4;
SET character_set_results = utf8mb4;
SET collation_connection  = utf8mb4_general_ci;
SET @saved_sql_mode       = @@sql_mode;
SET sql_mode              = 'ONLY_FULL_GROUP_BY,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE,NO_ZERO_DATE,ERROR_FOR_DIVISION_BY_ZERO,NO_ENGINE_SUBSTITUTION,TIME_ROUND_FRACTIONAL';
DELIMITER ;;
CREATE DEFINER=`root`@`localhost` TRIGGER `rf_bi` BEFORE INSERT ON `rf` FOR EACH ROW SET NEW.d = NEW.src
;;
DELIMITER ;
SET sql_mode              = @saved_sql_mode;
SET character_set_client  = @saved_cs_client;
SET character_set_results = @saved_cs_results;
SET collation_connection  = @saved_col_connection;

--
-- Table structure for table `rt`
--

DROP TABLE IF EXISTS `rt`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `rt` (
  `d` datetime DEFAULT NULL,
  `src` varchar(30) DEFAULT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `rt`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `rt` WRITE;
ALTER TABLE `rt` DISABLE KEYS;
ALTER TABLE `rt` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;
SET @saved_cs_client      = @@character_set_client;
SET @saved_cs_results     = @@character_set_results;
SET @saved_col_connection = @@collation_connection;
SET character_set_client  = utf8mb4;
SET character_set_results = utf8mb4;
SET collation_connection  = utf8mb4_general_ci;
SET @saved_sql_mode       = @@sql_mode;
SET sql_mode              = 'ONLY_FULL_GROUP_BY,STRICT_TRANS_TABLES,NO_ZERO_IN_DATE,NO_ZERO_DATE,ERROR_FOR_DIVISION_BY_ZERO,NO_ENGINE_SUBSTITUTION';
DELIMITER ;;
CREATE DEFINER=`root`@`localhost` TRIGGER `rt_bi` BEFORE INSERT ON `rt` FOR EACH ROW SET NEW.d = NEW.src
;;
DELIMITER ;
SET sql_mode              = @saved_sql_mode;
SET character_set_client  = @saved_cs_client;
SET character_set_results = @saved_cs_results;
SET collation_connection  = @saved_col_connection;

--
-- Table structure for table `ck`
--

DROP TABLE IF EXISTS `ck`;
# WARNING: NOT ENFORCED CHECK constraint `c1` of table `ck` dropped: MariaDB enforces every CHECK constraint
# WARNING: NOT ENFORCED CHECK constraint `c3` of table `ck` dropped: MariaDB enforces every CHECK constraint
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `ck` (
  `a` int DEFAULT NULL,
  `b` int DEFAULT NULL,
  `c` int DEFAULT NULL,
  CONSTRAINT `c2` CHECK ((`b` > 0)),
  CONSTRAINT `ck_chk_1` CHECK ((`c` <> _utf8mb4'NOT ENFORCED'))
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `ck`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `ck` WRITE;
ALTER TABLE `ck` DISABLE KEYS;
INSERT INTO `ck` VALUES
(-1,200,NULL);
ALTER TABLE `ck` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `cm`
--

DROP TABLE IF EXISTS `cm`;
# WARNING: table option COMPRESSION='zlib' of table `cm` dropped: MariaDB has PAGE_COMPRESSED instead
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `cm` (
  `a` int DEFAULT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `cm`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `cm` WRITE;
ALTER TABLE `cm` DISABLE KEYS;
INSERT INTO `cm` VALUES
(7);
ALTER TABLE `cm` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `cm3`
--

DROP TABLE IF EXISTS `cm3`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `cm3` (
  `a` int DEFAULT NULL
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `cm3`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `cm3` WRITE;
ALTER TABLE `cm3` DISABLE KEYS;
INSERT INTO `cm3` VALUES
(8);
ALTER TABLE `cm3` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `cf`
--

DROP TABLE IF EXISTS `cf`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `cf` (
  `a` int DEFAULT NULL,
  `b` int NOT NULL,
  `t` text
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `cf`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `cf` WRITE;
ALTER TABLE `cf` DISABLE KEYS;
INSERT INTO `cf` VALUES
(1,2,'x');
ALTER TABLE `cf` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `allx`
--

DROP TABLE IF EXISTS `allx`;
# WARNING: SRID 4326 of column `p` of table `allx` is latitude first in MySQL: ST_X(), ST_Y() and WKT give its coordinates the other way round in MariaDB
# WARNING: NOT ENFORCED CHECK constraint `x` of table `allx` dropped: MariaDB enforces every CHECK constraint
# WARNING: table option COMPRESSION='zlib' of table `allx` dropped: MariaDB has PAGE_COMPRESSED instead
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `allx` (
  `id` int NOT NULL,
  `p` point REF_SYSTEM_ID=4326 NOT NULL DEFAULT (point(0,0)) INVISIBLE,
  PRIMARY KEY (`id`),
  KEY `id` (`id`) IGNORED
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `allx`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `allx` WRITE;
ALTER TABLE `allx` DISABLE KEYS;
INSERT INTO `allx` (`id`, `p`) VALUES (1,0xE61000000101000000000000000000F03F0000000000000040);
ALTER TABLE `allx` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `plain`
--

DROP TABLE IF EXISTS `plain`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `plain` (
  `a` int DEFAULT NULL COMMENT '/*!80023 INVISIBLE */',
  `b` text
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `plain`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `plain` WRITE;
ALTER TABLE `plain` DISABLE KEYS;
ALTER TABLE `plain` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `mu`
--

DROP TABLE IF EXISTS `mu`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `mu` (
  `a` int DEFAULT NULL
) ENGINE=MyISAM DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;
SET character_set_client = @saved_cs_client;

--
-- Dumping data for table `mu`
--

SET @OLD_AUTOCOMMIT=@@AUTOCOMMIT, @@AUTOCOMMIT=0;
LOCK TABLES `mu` WRITE;
ALTER TABLE `mu` DISABLE KEYS;
INSERT INTO `mu` VALUES
(1),
(2);
ALTER TABLE `mu` ENABLE KEYS;
UNLOCK TABLES;
COMMIT;
SET AUTOCOMMIT=@OLD_AUTOCOMMIT;

--
-- Table structure for table `mm`
--

DROP TABLE IF EXISTS `mm`;
SET @saved_cs_client     = @@character_set_client;
SET character_set_client = utf8mb4;
CREATE TABLE `mm` (
  `a` int DEFAULT NULL
) ENGINE=MRG_MyISAM DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci INSERT_METHOD=LAST UNION=(`mu`);
SET character_set_client = @saved_cs_client;
SET TIME_ZONE=@OLD_TIME_ZONE;

SET SQL_MODE=@OLD_SQL_MODE;
SET FOREIGN_KEY_CHECKS=@OLD_FOREIGN_KEY_CHECKS;
SET UNIQUE_CHECKS=@OLD_UNIQUE_CHECKS;
SET CHARACTER_SET_CLIENT=@OLD_CHARACTER_SET_CLIENT;
SET CHARACTER_SET_RESULTS=@OLD_CHARACTER_SET_RESULTS;
SET COLLATION_CONNECTION=@OLD_COLLATION_CONNECTION;
/*M!100616 SET NOTE_VERBOSITY=@OLD_NOTE_VERBOSITY */;

-- Dump completed
