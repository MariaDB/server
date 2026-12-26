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

#ifndef MY_MEMCPY_SHORT_INCLUDED
#define MY_MEMCPY_SHORT_INCLUDED

/*
  The includer has included my_global.h.
*/

/* The longest length that my_memcpy_short() supports */
#define MY_MEMCPY_SHORT_MAX 32

/**
  Copy at most MY_MEMCPY_SHORT_MAX bytes.

  Every load and store has a constant size, so the compiler makes a single
  move of it. For example, GCC on x86-64 compiles the branches to:
    17..32 bytes: two 16-byte loads and stores (movdqu, movups)
     8..16 bytes: two 8-byte loads and stores (mov r64)
      4..7 bytes: two 4-byte loads and stores (mov r32)
      2..3 bytes: two 2-byte loads and stores (movzx, mov r16)
         1 byte : one 1-byte load and store (movzx, mov r8)
  The first and the last part overlap when the length is not twice the size
  of a part, so no bytes are left over.

  A call of memcpy() with a length that is not a constant is a call of a
  library routine that dispatches on the length: it compares the length with
  several thresholds to choose a code path before it moves any byte. For a
  length up to MY_MEMCPY_SHORT_MAX, that call and the length tests take
  longer than the loads and stores themselves.

  Measured with GCC 15.2 -O2 on an Intel Core i9-14900KF (a performance
  core) and glibc 2.41, in a loop of 20 million copies where the length is
  not known at compile time and memcpy() is called through the PLT. The
  times are nanoseconds per copy without the loop itself (0.64 ns), the
  median of 9 runs. Two separate runs differ by at most 0.01 ns for the
  same length, 0.04 ns for the table lengths and 0.16 ns for random lengths.

  The same length every time, so that every branch is predicted:
      length      memcpy()   my_memcpy_short()
      1           0.87       0.62
      2..3        0.87       0.50
      4..7        0.62       0.44
      8..15       0.62       0.37
      16          0.49       0.37
      17..31      0.49       0.20
      32          0.73       0.20

  Random lengths, so that branches are mispredicted:
      1..3        3.58       2.83
      4..7        0.73       0.43
      8..16       2.62       0.34
      17..32      2.01       0.34
      1..32       4.47       1.51

  The lengths of the columns of a table, 8 lengths in a fixed order that
  repeats, as in a row: memcpy() 2.20, my_memcpy_short() 1.24. A second
  table of 10 columns: 2.51 and 1.89.

  my_memcpy_short() is faster at every length from 1 to 32. The lengths 1
  to 3 with random values are slow for both functions, because both
  branch on the length.

  All the bytes are loaded before any is stored, so the source and the
  destination may overlap.

  @param to_arg    the destination
  @param from_arg  the source
  @param length    the number of bytes, at most MY_MEMCPY_SHORT_MAX
*/

/*
  Copy the first and the last "size" bytes of "length" bytes, through a
  variable of the type "type". Every size is a constant, so every memcpy()
  is a single move. All the bytes are loaded before any is stored.
*/
#define MY_MEMCPY_SHORT_PART(type, size) \
  do { \
    type first, last; \
    memcpy(&first, from, size); \
    memcpy(&last, from + length - (size), size); \
    memcpy(to, &first, size); \
    memcpy(to + length - (size), &last, size); \
  } while (0)

static inline void my_memcpy_short(void *to_arg, const void *from_arg,
                                   size_t length)
{
  typedef struct { uchar bytes[16]; } my_memcpy_short_16;
  uchar *to= (uchar*) to_arg;
  const uchar *from= (const uchar*) from_arg;
  /* The branches below cover the lengths up to 32 */
  compile_time_assert(MY_MEMCPY_SHORT_MAX <= 32);
  DBUG_ASSERT(length <= MY_MEMCPY_SHORT_MAX);
  if (length > 16)
  {
    /* 17..32 bytes. The two parts overlap when the length is less than 32 */
    MY_MEMCPY_SHORT_PART(my_memcpy_short_16, 16);
  }
  else if (length >= 8)
  {
    /* 8..16 bytes. The two parts overlap when the length is less than 16 */
    MY_MEMCPY_SHORT_PART(uint64, 8);
  }
  else if (length >= 4)
  {
    /* 4..7 bytes. The two parts overlap when the length is less than 8 */
    MY_MEMCPY_SHORT_PART(uint32, 4);
  }
  else if (length >= 2)
  {
    /* 2..3 bytes. The two parts overlap when the length is less than 4 */
    MY_MEMCPY_SHORT_PART(uint16, 2);
  }
  else if (length)
    *to= *from;
}

#undef MY_MEMCPY_SHORT_PART

#endif /* MY_MEMCPY_SHORT_INCLUDED */
