/* Copyright (c) 2026, MariaDB Corporation.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335  USA */

#include <my_global.h>
#include <my_sys.h>
#include <m_string.h>
#include <my_memset_short.h>
#include <tap.h>

#define GUARD 8
#define GUARD_BYTE 0xAA

/*
  Set every length from 0 to MY_MEMSET_SHORT_MAX to the given value, at
  every offset of the destination in a 16 byte window. The bytes around the
  destination must not change, and no byte of the destination may be left out.
*/
static int test_length(size_t length, uchar byte)
{
  size_t offset;

  for (offset= 0; offset < 16; offset++)
  {
    uchar to[GUARD + 16 + MY_MEMSET_SHORT_MAX + GUARD];
    uchar expected[sizeof(to)];

    memset(to, GUARD_BYTE, sizeof(to));
    memset(expected, GUARD_BYTE, sizeof(expected));
    memset(expected + GUARD + offset, byte, length);
    my_memset_short(to + GUARD + offset, byte, length);
    if (memcmp(to, expected, sizeof(to)))
      return 1;
  }
  return 0;
}


int main(int argc __attribute__((unused)), char **argv)
{
  static const uchar bytes[]= { 0x00, 0x20, 0x5A, 0x80, 0xFF };
  size_t length, i;
  MY_INIT(argv[0]);

  plan((MY_MEMSET_SHORT_MAX + 1) * (int) (sizeof(bytes) / sizeof(bytes[0])));
  for (i= 0; i < sizeof(bytes) / sizeof(bytes[0]); i++)
    for (length= 0; length <= MY_MEMSET_SHORT_MAX; length++)
      ok(!test_length(length, bytes[i]), "byte 0x%02X, length %u",
         (uint) bytes[i], (uint) length);

  my_end(0);
  return exit_status();
}
