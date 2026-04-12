#ifndef OPT_ICP_COST_INCLUDED
#define OPT_ICP_COST_INCLUDED

/* Copyright (c) 2026, Oracle and/or its affiliates.

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License, version 2.0,
   as published by the Free Software Foundation.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License, version 2.0, for more details.

   You should have received a copy of the GNU General Public License
   along with this program; if not, write to the Free Software
   Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301  USA */

#include "my_inttypes.h"  // uint

struct TABLE;
class Item;

/**
  Estimate the filter rate of ICP-pushable conditions for a given index.

  Traverses the WHERE condition tree and identifies conditions that
  reference only fields of the specified index. For each such condition,
  uses get_filtering_effect() to estimate selectivity. Returns the
  combined filter rate.

  This function is side-effect free — it does NOT modify any Item markers
  or flags. Safe to call during cost estimation.

  @param where_cond     The WHERE condition to analyze (may be nullptr)
  @param table          The table the index belongs to
  @param keyno          The index number
  @param used_key_parts Number of key parts used by the access method

  @return Filter rate 0.0~1.0. Returns 1.0 if no pushable conditions found.
*/
double estimate_icp_condition(const Item *where_cond, TABLE *table,
                              uint keyno, uint used_key_parts);

#endif /* OPT_ICP_COST_INCLUDED */
