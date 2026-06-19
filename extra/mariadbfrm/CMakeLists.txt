# Copyright (c) 2025, 2026, MariaDB
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335 USA

IF(NOT WITHOUT_SERVER)

    SET(FRM_PARSER_SOURCES
        mariadb_frm.cc
        frm_mocks.cc
    )

    MYSQL_ADD_EXECUTABLE(mariadb-frm ${FRM_PARSER_SOURCES})

    TARGET_INCLUDE_DIRECTORIES(mariadb-frm PRIVATE
        ${CMAKE_SOURCE_DIR}/sql
        ${CMAKE_BINARY_DIR}/sql
        ${CMAKE_BINARY_DIR}/include
        ${CMAKE_SOURCE_DIR}/tpool
        ${SSL_INCLUDE_DIRS}
    )

    IF(WITH_WSREP)
        TARGET_INCLUDE_DIRECTORIES(mariadb-frm PRIVATE
            ${CMAKE_SOURCE_DIR}/wsrep-lib/include
            ${CMAKE_SOURCE_DIR}/wsrep-lib/wsrep-API/v26
        )
    ENDIF()

    TARGET_COMPILE_DEFINITIONS(mariadb-frm PRIVATE
        MYSQL_SERVER
    )

    TARGET_LINK_LIBRARIES(mariadb-frm
        sql
        mysys
        strings
        dbug
        mysys_ssl
        MariaDB::zlib
        ${SSL_LIBRARIES}
        ${CMAKE_THREAD_LIBS_INIT}
    )

    ADD_DEPENDENCIES(mariadb-frm GenError)

ENDIF(NOT WITHOUT_SERVER)
