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

#include "sql/opt_icp_cost.h"

#include <algorithm>

#include "sql/field.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/key.h"
#include "sql/sql_optimizer.h"  // uses_index_fields_only
#include "sql/table.h"

/**
  Check if a leaf condition is an equality on one of the first
  used_key_parts of the index. These are already reflected in
  rows_fetched and must not be double-counted.
*/
static bool is_leading_key_part_equality(const Item *item, TABLE *table,
                                         uint keyno, uint used_key_parts) {
  if (item->type() != Item::FUNC_ITEM) return false;

  const auto *func = down_cast<const Item_func *>(item);
  if (func->functype() != Item_func::EQ_FUNC) return false;

  for (uint arg_idx = 0; arg_idx < func->argument_count(); arg_idx++) {
    const Item *arg = func->arguments()[arg_idx];
    if (arg->type() == Item::FIELD_ITEM) {
      const auto *field_item = down_cast<const Item_field *>(arg);
      if (field_item->field->table != table) continue;

      const KEY *key_info = &table->key_info[keyno];
      for (uint kp = 0;
           kp < used_key_parts && kp < key_info->user_defined_key_parts;
           kp++) {
        if (key_info->key_part[kp].field == field_item->field) return true;
      }
    }
  }
  return false;
}

/**
  Recursively estimate the ICP filter rate for a condition tree.
*/
static double estimate_icp_filter_recursive(const Item *cond, TABLE *table,
                                            uint keyno, uint used_key_parts) {
  if (cond == nullptr) return 1.0;

  if (cond->type() == Item::COND_ITEM) {
    // const_cast needed because Item_cond::argument_list() is not
    // const-qualified in MySQL's codebase. We only iterate, never modify.
    auto *cond_item = down_cast<Item_cond *>(const_cast<Item *>(cond));
    bool is_and = (cond_item->functype() == Item_func::COND_AND_FUNC);

    double combined = is_and ? 1.0 : 0.0;
    List_iterator_fast<Item> li(*cond_item->argument_list());
    Item *sub_item;

    while ((sub_item = li++)) {
      double sub_filter =
          estimate_icp_filter_recursive(sub_item, table, keyno,
                                        used_key_parts);
      if (is_and) {
        combined *= sub_filter;
      } else {
        // P(A OR B) = 1 - (1-P(A))*(1-P(B)) (inclusion-exclusion)
        combined = 1.0 - (1.0 - combined) * (1.0 - sub_filter);
      }
    }

    return combined;
  }

  // Leaf condition: check if it uses only index fields
  Item *non_const_cond = const_cast<Item *>(cond);
  if (!uses_index_fields_only(non_const_cond, table, keyno,
                              /*other_tbls_ok=*/false)) {
    return 1.0;  // Not pushable — no filtering at index level
  }

  // Skip leading key part equalities (already in rows_fetched)
  if (is_leading_key_part_equality(cond, table, keyno, used_key_parts)) {
    return 1.0;
  }

  // Estimate selectivity based on condition type using MySQL's default
  // filter constants. Avoids calling get_filtering_effect() which has
  // internal state requirements that may not be met during range
  // optimization.
  if (cond->type() == Item::FUNC_ITEM) {
    const auto *func = down_cast<const Item_func *>(cond);
    switch (func->functype()) {
      case Item_func::EQ_FUNC:
      case Item_func::EQUAL_FUNC:
        return COND_FILTER_EQUALITY;
      case Item_func::LT_FUNC:
      case Item_func::LE_FUNC:
      case Item_func::GT_FUNC:
      case Item_func::GE_FUNC:
      case Item_func::NE_FUNC:
        return COND_FILTER_INEQUALITY;
      case Item_func::BETWEEN:
        return COND_FILTER_BETWEEN;
      case Item_func::ISNULL_FUNC:
      case Item_func::ISNOTNULL_FUNC:
        return COND_FILTER_INEQUALITY;
      case Item_func::IN_FUNC:
        return COND_FILTER_EQUALITY;
      default:
        return COND_FILTER_INEQUALITY;
    }
  }

  return COND_FILTER_INEQUALITY;
}

double estimate_icp_condition(const Item *where_cond, TABLE *table,
                              uint keyno, uint used_key_parts) {
  if (where_cond == nullptr || table == nullptr) return 1.0;

  double filter_rate =
      estimate_icp_filter_recursive(where_cond, table, keyno, used_key_parts);

  if (filter_rate < 0.0) filter_rate = 0.0;
  if (filter_rate > 1.0) filter_rate = 1.0;

  return filter_rate;
}
