/* Copyright (c) 2008, 2023, Oracle and/or its affiliates.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License, version 2.0,
  as published by the Free Software Foundation.

  This program is also distributed with certain software (including
  but not limited to OpenSSL) that is licensed under separate terms,
  as designated in a particular file or component or in included license
  documentation.  The authors of MySQL hereby grant you an additional
  permission to link the program and your derivative works with the
  separately licensed software that they have included with MySQL.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License, version 2.0, for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software Foundation,
  51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA */

#include "my_global.h"
#include "cursor_by_thread_connect_attr.h"
#include "pfs_buffer_container.h"
#include "sql_class.h"
#include "mysqld_thd_manager.h"

/** Copies the connection attributes of every THD into the cursor. */
class Copy_thd_connect_attrs : public Do_THD_Impl
{
public:
  explicit Copy_thd_connect_attrs(cursor_by_thread_connect_attr *cursor)
    : m_cursor(cursor)
  {}

  void operator()(THD *thd) override
  {
    m_cursor->add_thd(thd);
  }

private:
  cursor_by_thread_connect_attr *m_cursor;
};

static int cmp_thread_id(const void *a, const void *b)
{
  ulonglong id_a= static_cast<const thd_connect_attrs *>(a)->m_thread_id;
  ulonglong id_b= static_cast<const thd_connect_attrs *>(b)->m_thread_id;
  return id_a < id_b ? -1 : id_a > id_b;
}

ha_rows
cursor_by_thread_connect_attr::get_row_count(void)
{
  /*
    The real number of attributes per thread does not matter,
    we only need to hint the optimizer there are many per thread,
    so abusing session_connect_attrs_size_per_thread
    (which is a number of bytes, not attributes)
  */
  return (pfs_enabled ? global_thread_container.get_row_count() :
          THD_count::value()) * session_connect_attrs_size_per_thread;
}

cursor_by_thread_connect_attr::cursor_by_thread_connect_attr(
  const PFS_engine_table_share *share) :
  PFS_engine_table(share, &m_pos), m_row_exists(false),
  m_thd_attrs(PSI_INSTRUMENT_MEM, 0)
{}

/**
  With performance_schema=OFF there is no PFS_thread, so take a snapshot
  of the connection attributes kept in THD, sorted by thread id.
*/
int cursor_by_thread_connect_attr::rnd_init(bool scan)
{
  if (!pfs_enabled && pfs_initialized)
  {
    Copy_thd_connect_attrs visitor(this);
    m_thd_attrs.clear();
    m_thd_attrs_buf.length(0);
    Global_THD_manager::get_instance()->do_for_all_thd(&visitor);
    m_thd_attrs.sort(cmp_thread_id);
  }
  return 0;
}

void cursor_by_thread_connect_attr::add_thd(THD *thd)
{
  mysql_mutex_lock(&thd->LOCK_thd_data);
  const THD::Connect_attrs &attrs= thd->connect_attrs;
  if (attrs.attrs && thd_fits(thd))
  {
    thd_connect_attrs row= {thd->thread_id, m_thd_attrs_buf.length(),
                            attrs.attrs_length, attrs.cs_number};
    if (!m_thd_attrs_buf.append(attrs.attrs, attrs.attrs_length))
      m_thd_attrs.append(row);
  }
  mysql_mutex_unlock(&thd->LOCK_thd_data);
}

void cursor_by_thread_connect_attr::make_thd_row(const thd_connect_attrs *attrs,
                                                 uint ordinal)
{
  const CHARSET_INFO *cs= get_charset(attrs->m_cs_number, MYF(0));

  m_row_exists= false;
  if (cs)
    fill_row(m_thd_attrs_buf.ptr() + attrs->m_offset, attrs->m_length, cs,
             (ulong) attrs->m_thread_id, ordinal);
}

int cursor_by_thread_connect_attr::rnd_next(void)
{
  PFS_thread *thread;
  bool has_more_thread= true;

  if (!pfs_enabled)
  {
    for (m_pos.set_at(&m_next_pos);
         m_pos.m_index_1 < m_thd_attrs.elements();
         m_pos.next_thread())
    {
      const thd_connect_attrs *attrs= &m_thd_attrs.at(m_pos.m_index_1);
      make_thd_row(attrs, m_pos.m_index_2);
      if (m_row_exists)
      {
        m_next_pos.set_after(&m_pos);
        /* Position by thread id, it survives a new rnd_init() */
        m_pos.m_index_1= (uint) attrs->m_thread_id;
        return 0;
      }
    }
    return HA_ERR_END_OF_FILE;
  }

  for (m_pos.set_at(&m_next_pos);
       has_more_thread;
       m_pos.next_thread())
  {
    thread= global_thread_container.get(m_pos.m_index_1, & has_more_thread);
    if (thread != NULL)
    {
      make_row(thread, m_pos.m_index_2);
      if (m_row_exists)
      {
        m_next_pos.set_after(&m_pos);
        return 0;
      }
    }
  }

  return HA_ERR_END_OF_FILE;
}


int cursor_by_thread_connect_attr::rnd_pos(const void *pos)
{
  PFS_thread *thread;

  set_position(pos);

  if (!pfs_enabled)
  {
    thd_connect_attrs key= {m_pos.m_index_1, 0, 0, 0};
    const thd_connect_attrs *attrs= m_thd_attrs.elements() ?
      (const thd_connect_attrs *) bsearch(&key, m_thd_attrs.front(),
                                          m_thd_attrs.elements(),
                                          sizeof(key), cmp_thread_id) :
      NULL;
    if (attrs)
    {
      make_thd_row(attrs, m_pos.m_index_2);
      if (m_row_exists)
        return 0;
    }
    return HA_ERR_RECORD_DELETED;
  }

  thread= global_thread_container.get(m_pos.m_index_1);
  if (thread != NULL)
  {
    make_row(thread, m_pos.m_index_2);
    if (m_row_exists)
      return 0;
  }

  return HA_ERR_RECORD_DELETED;
}


void cursor_by_thread_connect_attr::reset_position(void)
{
  m_pos.reset();
  m_next_pos.reset();
}
