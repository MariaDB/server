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
#include <my_memcpy_short.h>
#include <tap.h>

#define GUARD 8
#define GUARD_BYTE 0xAA

/*
  Copy every length from 0 to MY_MEMCPY_SHORT_MAX between two separate
  buffers. The source bytes are all different, so that a part that is copied
  from a wrong offset, or a byte that is left out, is found. The bytes
  around the destination must not change.
*/
static int test_separate(size_t length)
{
  uchar from[MY_MEMCPY_SHORT_MAX];
  uchar to[GUARD + MY_MEMCPY_SHORT_MAX + GUARD];
  size_t i;

  for (i= 0; i < sizeof(from); i++)
    from[i]= (uchar) (i * 7 + 3);
  memset(to, GUARD_BYTE, sizeof(to));
  my_memcpy_short(to + GUARD, from, length);

  if (memcmp(to + GUARD, from, length))
    return 1;
  for (i= 0; i < GUARD; i++)
    if (to[i] != GUARD_BYTE)
      return 1;
  for (i= GUARD + length; i < sizeof(to); i++)
    if (to[i] != GUARD_BYTE)
      return 1;
  return 0;
}


/*
  Copy within one buffer, with the destination shifted from the source by
  every distance from 1 to length, forward or backward. The result must be
  the one of memmove().
*/
static int test_overlap(size_t length, my_bool forward)
{
  size_t distance;

  for (distance= 1; distance <= length; distance++)
  {
    uchar buf[3 * MY_MEMCPY_SHORT_MAX], expected[3 * MY_MEMCPY_SHORT_MAX];
    size_t i, src= MY_MEMCPY_SHORT_MAX;
    size_t dst= forward ? src + distance : src - distance;

    for (i= 0; i < sizeof(buf); i++)
      buf[i]= (uchar) (i * 13 + 5);
    memcpy(expected, buf, sizeof(buf));
    memmove(expected + dst, expected + src, length);
    my_memcpy_short(buf + dst, buf + src, length);
    if (memcmp(buf, expected, sizeof(buf)))
      return 1;
  }
  return 0;
}


int main(int argc __attribute__((unused)), char **argv)
{
  size_t length;
  MY_INIT(argv[0]);

  plan(3 * (MY_MEMCPY_SHORT_MAX + 1));
  for (length= 0; length <= MY_MEMCPY_SHORT_MAX; length++)
    ok(!test_separate(length), "separate buffers, length %u", (uint) length);
  for (length= 0; length <= MY_MEMCPY_SHORT_MAX; length++)
    ok(!test_overlap(length, TRUE), "overlap, destination after the source, "
       "length %u", (uint) length);
  for (length= 0; length <= MY_MEMCPY_SHORT_MAX; length++)
    ok(!test_overlap(length, FALSE), "overlap, destination before the source, "
       "length %u", (uint) length);

  my_end(0);
  return exit_status();
}
