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

#ifndef GCALC_INSIDE_MBR_INCLUDED
#define GCALC_INSIDE_MBR_INCLUDED

#include "spatial.h"

#ifdef HAVE_SPATIAL

/*
  Stores into the scan the points, lines and polygons whose bounding box
  intersects a given box, and an empty shape in place of each other part.
  A part outside the box is disjoint from every geometry inside the box,
  yet its points add to the cost of the scan.  The empty shapes keep the
  number of operands announced by start_collection().

  The bounding box of a line or polygon is known after its last point, so
  its points wait here until complete_line() or complete_poly() passes
  them on to the scan.
*/

class Gcalc_operation_transporter_inside_mbr :
  public Gcalc_operation_transporter
{
  const MBR *m_filter;
  /* Bounding box of the line or polygon being received. */
  MBR m_mbr;
  /* Coordinates of the line or polygon being received, x before y. */
  String m_points;
  /* Offset into m_points of the end of each ring of the polygon. */
  String m_ring_ends;
  bool m_stored_any;
  int store_points(const char *pt, const char *end);
public:
  Gcalc_operation_transporter_inside_mbr(Gcalc_function *fn, Gcalc_heap *heap,
                                         const MBR *filter) :
    Gcalc_operation_transporter(fn, heap), m_filter(filter),
    m_stored_any(false) {}

  int single_point(double x, double y) override;
  int start_line() override;
  int complete_line() override;
  int start_poly() override;
  int complete_poly() override;
  int start_ring() override;
  int complete_ring() override;
  int add_point(double x, double y) override;
  bool stored_any_shape() const { return m_stored_any; }
};


/*
  Receives the points, lines and polygons of a geometry and discards
  them.  Reading an operand through it finds a malformed part, such as a
  linestring of zero points, in an operand left unstored because the
  bounding boxes already show the operands disjoint.  The computation of
  the bounding box checks that the stated number of points fits in the
  data, and a count of zero passes that check.
*/

class Gcalc_discard_transporter : public Gcalc_shape_transporter
{
public:
  Gcalc_discard_transporter() : Gcalc_shape_transporter(NULL) {}
  int single_point(double, double) override { return 0; }
  int start_line() override { return 0; }
  int complete_line() override { return 0; }
  int start_poly() override { return 0; }
  int complete_poly() override { return 0; }
  int start_ring() override { return 0; }
  int complete_ring() override { return 0; }
  int add_point(double, double) override { return 0; }
};

#endif /*HAVE_SPATIAL*/
#endif /*GCALC_INSIDE_MBR_INCLUDED*/
