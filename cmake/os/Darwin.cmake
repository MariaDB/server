# Copyright (C) 2026 MariaDB Foundation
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
# Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1335  USA

# This file includes macOS specific options and quirks.

# Homebrew puts headers of all installed libraries in one directory, and some
# library lookups add it as a plain -I, which shadows the SYSTEM OpenSSL path
# and lets -Werror fail on warnings in 3rd party headers. Make it a system
# include directory. Flags are used rather than INCLUDE_DIRECTORIES, because
# subprojects (libmariadb) do not inherit the latter, and the compiler ignores
# a -I that is also given as -isystem.
EXECUTE_PROCESS(COMMAND brew --prefix
  OUTPUT_VARIABLE HOMEBREW_PREFIX
  OUTPUT_STRIP_TRAILING_WHITESPACE
  ERROR_QUIET)
IF(HOMEBREW_PREFIX AND IS_DIRECTORY "${HOMEBREW_PREFIX}/include")
  SET(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -isystem ${HOMEBREW_PREFIX}/include")
  SET(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -isystem ${HOMEBREW_PREFIX}/include")
ENDIF()
