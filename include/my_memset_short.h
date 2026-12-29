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

#ifndef MY_MEMSET_SHORT_INCLUDED
#define MY_MEMSET_SHORT_INCLUDED

/*
  The includer has included my_global.h.
*/

/* The longest length that my_memset_short() supports */
#define MY_MEMSET_SHORT_MAX 32

/**
  Set at most MY_MEMSET_SHORT_MAX bytes to one value.

  The value is repeated in a 64 bit word, and the bytes are written with
  stores of a constant size, so the compiler makes a single move of each.
  The lengths are handled like those of my_memcpy_short():
    17..32 bytes: four 8-byte stores, the last two ending at the last byte
     8..16 bytes: two 8-byte stores, the second one ending at the last byte
      4..7 bytes: two 4-byte stores, the second one ending at the last byte
      2..3 bytes: two 2-byte stores, the second one ending at the last byte
         1 byte : one 1-byte store
  The stores overlap when the length is not a multiple of the size of a
  store, so no bytes are left over.

  Unlike memset(), the function is not a call of a library routine that
  dispatches on the length.

  @param to_arg    the destination
  @param byte      the value of every byte
  @param length    the number of bytes, at most MY_MEMSET_SHORT_MAX
*/

static inline void my_memset_short(void *to_arg, uchar byte, size_t length)
{
  uchar *to= (uchar*) to_arg;
  const uint64 value= (uint64) byte * 0x0101010101010101ULL;
  compile_time_assert(MY_MEMSET_SHORT_MAX == 32);
  DBUG_ASSERT(length <= MY_MEMSET_SHORT_MAX);
  if (length > 16)
  {
    /* 17..32 bytes. The stores overlap when the length is less than 32 */
    memcpy(to, &value, 8);
    memcpy(to + 8, &value, 8);
    memcpy(to + length - 16, &value, 8);
    memcpy(to + length - 8, &value, 8);
  }
  else if (length >= 8)
  {
    /* 8..16 bytes. The stores overlap when the length is less than 16 */
    memcpy(to, &value, 8);
    memcpy(to + length - 8, &value, 8);
  }
  else if (length >= 4)
  {
    /* 4..7 bytes. The stores overlap when the length is less than 8 */
    const uint32 value4= (uint32) value;
    memcpy(to, &value4, 4);
    memcpy(to + length - 4, &value4, 4);
  }
  else if (length >= 2)
  {
    /* 2..3 bytes. The stores overlap when the length is less than 4 */
    const uint16 value2= (uint16) value;
    memcpy(to, &value2, 2);
    memcpy(to + length - 2, &value2, 2);
  }
  else if (length)
    *to= byte;
}

#endif /* MY_MEMSET_SHORT_INCLUDED */
