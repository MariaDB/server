# Copyright (c) 2025, MariaDB corporation. All rights reserved.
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
# Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA
FIND_PACKAGE(CURL 7.32.0)
IF(NOT CURL_FOUND)
  MESSAGE_ONCE(WARNING
    "AI_EMBED plugin requires curl development package version 7.32.0 or newer")
  RETURN()
ENDIF()

SET_PACKAGE_PROPERTIES(CURL PROPERTIES TYPE REQUIRED)

INCLUDE_DIRECTORIES(${CURL_INCLUDE_DIRS})

SET(CPACK_RPM_ai-embed_PACKAGE_SUMMARY "AI_EMBED function for MariaDB" PARENT_SCOPE)
SET(CPACK_RPM_ai-embed_PACKAGE_DESCRIPTION
    "This plugin provides the AI_EMBED() SQL function to generate vector
embeddings using external embedding services."
    PARENT_SCOPE)

MYSQL_ADD_PLUGIN(
    ai_embed plugin.cc
    LINK_LIBRARIES ${CURL_LIBRARIES}
    CONFIG ai_embed.cnf
    COMPONENT ai-embed
    RECOMPILE_FOR_EMBEDDED
)
