/*
   Copyright (c) 2026, MariaDB

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; version 2 of the License.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1335  USA */

#include "mariadb.h"

#ifdef HAVE_SPATIAL

#include "gcalc_inside_mbr.h"

static const size_t ALLOC_INCREMENT= 512;


int Gcalc_operation_transporter_inside_mbr::store_points(const char *pt,
                                                         const char *end)
{
  double x, y;
  for (; pt < end; pt+= POINT_DATA_SIZE)
  {
    x= y= 0.0;
    float8get(x, pt);
    float8get(y, pt + SIZEOF_STORED_DOUBLE);
    if (Gcalc_operation_transporter::add_point(x, y))
      return 1;
  }
  return 0;
}


int Gcalc_operation_transporter_inside_mbr::single_point(double x, double y)
{
  MBR point(x, y, x, y);

  if (!point.intersects(m_filter))
    return empty_shape();
  m_stored_any= true;
  return Gcalc_operation_transporter::single_point(x, y);
}


int Gcalc_operation_transporter_inside_mbr::start_line()
{
  m_mbr= MBR();
  m_points.length(0);
  return 0;
}


int Gcalc_operation_transporter_inside_mbr::complete_line()
{
  if (!m_mbr.intersects(m_filter))
    return empty_shape();
  m_stored_any= true;
  return Gcalc_operation_transporter::start_line() ||
         store_points(m_points.ptr(), m_points.end()) ||
         Gcalc_operation_transporter::complete_line();
}


int Gcalc_operation_transporter_inside_mbr::start_poly()
{
  m_mbr= MBR();
  m_points.length(0);
  m_ring_ends.length(0);
  return 0;
}


int Gcalc_operation_transporter_inside_mbr::complete_poly()
{
  const char *pt= m_points.ptr();
  const char *ring_end;

  if (!m_mbr.intersects(m_filter))
    return empty_shape();
  m_stored_any= true;
  if (Gcalc_operation_transporter::start_poly())
    return 1;
  for (ring_end= m_ring_ends.ptr(); ring_end < m_ring_ends.end();
       ring_end+= 4)
  {
    const char *end= m_points.ptr() + uint4korr(ring_end);

    if (Gcalc_operation_transporter::start_ring() ||
        store_points(pt, end) ||
        Gcalc_operation_transporter::complete_ring())
      return 1;
    pt= end;
  }
  return Gcalc_operation_transporter::complete_poly();
}


int Gcalc_operation_transporter_inside_mbr::start_ring()
{
  return 0;
}


int Gcalc_operation_transporter_inside_mbr::complete_ring()
{
  if (m_ring_ends.reserve(4, ALLOC_INCREMENT))
    return 1;
  m_ring_ends.q_append((uint32) m_points.length());
  return 0;
}


int Gcalc_operation_transporter_inside_mbr::add_point(double x, double y)
{
  if (m_points.reserve(POINT_DATA_SIZE, ALLOC_INCREMENT))
    return 1;
  m_points.q_append(x);
  m_points.q_append(y);
  m_mbr.add_xy(x, y);
  return 0;
}

#endif /*HAVE_SPATIAL*/
