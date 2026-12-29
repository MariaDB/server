#ifndef HA_FIELD_BUFFERS_INCLUDED
#define HA_FIELD_BUFFERS_INCLUDED

/*
   Copyright (c) 2026, MariaDB Corporation.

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

#include "sql_array.h"
#include "field.h"

/**
  Per-Field buffers of a handler: one string (Binary_string) for every column
  of the table. A storage engine (e.g. Federated*) that fills BLOB/TEXT fields
  with Field::store_text(), which keeps the data in Field_blob::value, uses
  them to keep the data instead, see store_text_and_swap().
*/
class Handler_field_buffers : private Malloc_array<Binary_string>
{
public:
  Handler_field_buffers()
    : Malloc_array<Binary_string>(STRING_PSI_MEMORY_KEY) {}
  using Malloc_array<Binary_string>::free;
  /**
    Allocate the array of empty strings, one for every column of the table,
    if the table has BLOB/TEXT columns, otherwise the array stays empty. The
    buffers of the elements are allocated when a value is stored.
    @retval false  Success
    @retval true   Out of memory
  */
  bool alloc_for_table(const TABLE_SHARE *share)
  {
    DBUG_EXECUTE_IF("simulate_field_buffers_oom", return true;);
    return alloc(share->blob_fields ? share->fields : 0);
  }
  /**
    Free the buffers of the elements that have more than "max_size" bytes
    allocated, e.g. before the handler goes back to the table cache.
  */
  void free_buffers_larger_than(uint32 max_size)
  {
    for (size_t i= 0; i < size(); i++)
    {
      if ((*this)[i].alloced_length() > max_size)
        (*this)[i].free();
    }
  }
  /**
    Store a value that the handler read from its storage into a field. The
    data of a BLOB/TEXT field is moved out of Field_blob::value into the
    element of this array for the column, so a copy of the row (e.g.
    record[1] for UPDATE) does not point to memory that the next store() into
    the field reallocates or overwrites (MDEV-29459). The data stays valid
    until the handler reads the next row. See Field_blob::swap_value_with().
    alloc_for_table() must have been called for the table of the field.

    @retval 0                  Success
    @retval HA_ERR_OUT_OF_MEM  The value could not be stored
  */
  int store_text_and_swap(Field *field, const char *from, size_t length,
                          CHARSET_INFO *cs)
  {
    const bool is_blob= field->flags & BLOB_FLAG;
    /*
      Field::store() returns a negative value on an error. Field_blob and
      Field_varstring_compressed return it when they cannot allocate memory,
      and set the field to an empty value. Do not return such a row with a
      silently emptied value. A positive value is a warning (e.g.
      truncation), which is ignored. Field_geom also returns a negative
      value, after it has reported its own error, but an engine that calls
      this method cannot have GEOMETRY columns (Federated* does not).
    */
    if (field->store_text(from, length, cs) < 0)
      return HA_ERR_OUT_OF_MEM;
    if (is_blob)
    {
      DBUG_ASSERT(size() == field->table->s->fields);
      Field_blob *blob= static_cast<Field_blob*>(field);
      Binary_string *element= &(*this)[field->field_index];
      blob->swap_value_with(element);
      /*
        The data is now in the element, or the value is empty. If it is
        somewhere else (Field_geom can point to "from"), it would dangle.
      */
      DBUG_ASSERT(!blob->get_ptr() ||
                  blob->get_ptr() == reinterpret_cast<const uchar*>
                                       (element->ptr()));
    }
    return 0;
  }
};

#endif /* HA_FIELD_BUFFERS_INCLUDED */
