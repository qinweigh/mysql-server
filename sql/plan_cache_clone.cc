/*
  Plan cache helpers: deep-clone and rebind whitelisted AccessPath nodes.
  See sql/plan_cache_clone.h for the high-level contract.
*/

#include "sql/plan_cache_clone.h"

#include <cstddef>
#include <cstring>

#include "my_alloc.h"
#include "sql/field.h"
#include "sql/item.h"
#include "sql/item_cmpfunc.h"
#include "sql/item_func.h"
#include "sql/join_optimizer/access_path.h"
#include "sql/range_optimizer/range_optimizer.h"
#include "sql/sql_class.h"
#include "sql/sql_const.h"
#include "sql/sql_executor.h"        // read_const
#include "sql/sql_opt_exec_shared.h"  // Index_lookup, JOIN_TAB
#include "sql/sql_optimizer.h"        // JOIN
#include "sql/sql_prepare.h"          // Ps_plan_cache_entry
#include "sql/sql_select.h"           // init_ref, init_ref_part
#include "sql/table.h"

namespace {

constexpr double kUnknownCost = -1.0;

/*
  Reset cost / rowcount / predicate state on the clone so that the hit
  path never inherits optimizer-time estimates that only made sense while
  the original JOIN was alive.
*/
void reset_plan_cache_bookkeeping(AccessPath *dst) {
  dst->iterator = nullptr;
  dst->secondary_engine_data = nullptr;
  dst->cost = kUnknownCost;
  dst->init_cost = kUnknownCost;
  dst->init_once_cost = 0.0;
  dst->cost_before_filter = kUnknownCost;
  dst->num_output_rows_before_filter = kUnknownRowCount;
  dst->set_num_output_rows(kUnknownRowCount);
  dst->filter_predicates.Clear();
  dst->delayed_predicates.Clear();
  dst->parameter_tables = 0;
  dst->ordering_state = 0;
  dst->immediate_update_delete_table = -1;
}

/*
  Verify that @a item is entirely made of Item shapes whose in-place
  mutations across executes are confined to Item_field::field (which we
  rebind) and Item_param value slots (which the executor rebinds).
  No constant-folding-prone composites are allowed here: if the optimizer
  rewrites the tree, the caller's pointer-equality check against
  Query_block::where_cond() fails first and we never get here; this is the
  second line of defense in case the optimizer mutates in place.
*/
bool is_condition_shape_supported(const Item *item) {
  if (item == nullptr) return false;
  switch (item->type()) {
    case Item::FIELD_ITEM:
    case Item::PARAM_ITEM:
    case Item::INT_ITEM:
    case Item::STRING_ITEM:
    case Item::DECIMAL_ITEM:
    case Item::REAL_ITEM:
    case Item::NULL_ITEM:
      return true;
    case Item::FUNC_ITEM: {
      const Item_func *f = down_cast<const Item_func *>(item);
      const Item_func::Functype ft = f->functype();
      if (ft != Item_func::EQ_FUNC && ft != Item_func::BETWEEN) return false;
      for (uint i = 0; i < f->arg_count; ++i) {
        if (!is_condition_shape_supported(f->arguments()[i])) return false;
      }
      return true;
    }
    default:
      return false;
  }
}

/*
  Deep-copy the payload of an INDEX_RANGE_SCAN AccessPath onto @a target.
  Returns false on success. On failure, partial allocations may remain on
  @a target but are owned by it (will be reclaimed when the MEM_ROOT is
  cleared), so callers should treat the target entry as invalid.
*/
bool clone_index_range_scan_payload(const AccessPath *src, AccessPath *dst,
                                    MEM_ROOT *target) {
  const auto &s = src->index_range_scan();
  auto &d = dst->index_range_scan();

  // Scalar bits can be copied through the generated struct assignment.
  d = s;

  // --- used_key_part (array of POD KEY_PART structs) ---
  if (s.num_used_key_parts > 0 && s.used_key_part != nullptr) {
    KEY_PART *kp_dst = target->ArrayAlloc<KEY_PART>(s.num_used_key_parts);
    if (kp_dst == nullptr) return true;
    std::memcpy(kp_dst, s.used_key_part,
                sizeof(KEY_PART) * s.num_used_key_parts);
    // NOTE: kp_dst[i].field still points at the Field objects owned by the
    // optimizer-time TABLE. rebind_access_path_for_plan_cache() will
    // retarget every Field* to the freshly-opened TABLE on every execute.
    d.used_key_part = kp_dst;
  } else {
    d.used_key_part = nullptr;
  }

  // --- ranges (array of pointers to QUICK_RANGE objects) ---
  if (s.num_ranges > 0 && s.ranges != nullptr) {
    QUICK_RANGE **ranges_dst =
        target->ArrayAlloc<QUICK_RANGE *>(s.num_ranges);
    if (ranges_dst == nullptr) return true;
    for (unsigned i = 0; i < s.num_ranges; ++i) {
      const QUICK_RANGE *r_src = s.ranges[i];
      if (r_src == nullptr) {
        ranges_dst[i] = nullptr;
        continue;
      }
      // QUICK_RANGE's mem_root ctor deep-copies min_key/max_key buffers
      // (min_length+1 / max_length+1 bytes) into @a target.
      QUICK_RANGE *r_dst = new (target) QUICK_RANGE(
          target, r_src->min_key, r_src->min_length, r_src->min_keypart_map,
          r_src->max_key, r_src->max_length, r_src->max_keypart_map,
          r_src->flag, r_src->rkey_func_flag);
      if (r_dst == nullptr) return true;
      // The mem_root ctor clamps the widened u16 fields back from uint; the
      // source still holds the canonical values, so re-mirror them to stay
      // bit-exact with the original even if widening semantics change.
      r_dst->flag = r_src->flag;
      r_dst->rkey_func_flag = r_src->rkey_func_flag;
      ranges_dst[i] = r_dst;
    }
    d.ranges = ranges_dst;
  } else {
    d.ranges = nullptr;
  }

  return false;
}

/*
  Recursive version of the public clone. The `canonical_where_cond` gate is
  only meaningful for the root FILTER node at the top; when we recurse into
  a FILTER's child we pass nullptr so nested FILTERs are rejected (out of
  scope for V2 Phase B).
*/
AccessPath *clone_access_path_recursive(const AccessPath *src,
                                        MEM_ROOT *target,
                                        const Item *canonical_where_cond);

bool clone_filter_payload(const AccessPath *src, AccessPath *dst,
                          MEM_ROOT *target,
                          const Item *canonical_where_cond) {
  const auto &s = src->filter();

  // Guard 0: subquery materialization inside the predicate is out of scope;
  // it would require us to also cache the subquery plans.
  if (s.materialize_subqueries) return true;

  // Guard 1: the condition pointer must be literally the parser's stmt-arena
  // WHERE tree. If the optimizer rewrote the condition (constant folding,
  // optimize_cond, IN->OR expansion, etc.) the pointer won't match and we
  // refuse to cache.
  if (canonical_where_cond == nullptr) return true;
  if (s.condition != canonical_where_cond) return true;

  // Guard 2: tight Item-shape whitelist — see is_condition_shape_supported.
  if (!is_condition_shape_supported(s.condition)) return true;

  // Guard 3: the wrapped child must itself be a whitelisted leaf access
  // method. Nested FILTERs are not allowed (pass nullptr to recursion).
  AccessPath *child_clone =
      clone_access_path_recursive(s.child, target, /*canonical=*/nullptr);
  if (child_clone == nullptr) return true;

  // Shallow-copy the Item* — its target lives on the PS stmt_arena, whose
  // lifetime strictly outlives this cache entry (invalidate_cached_plan is
  // called from dealloc / reprepare paths before the stmt_arena is freed).
  auto &d = dst->filter();
  d.child = child_clone;
  d.condition = s.condition;
  d.materialize_subqueries = false;
  return false;
}

AccessPath *clone_access_path_recursive(const AccessPath *src,
                                        MEM_ROOT *target,
                                        const Item *canonical_where_cond) {
  if (src == nullptr || target == nullptr) return nullptr;

  switch (src->type) {
    case AccessPath::TABLE_SCAN:
    case AccessPath::INDEX_SCAN:
    case AccessPath::INDEX_RANGE_SCAN:
    case AccessPath::FILTER:
    case AccessPath::FAKE_SINGLE_ROW:
      // FAKE_SINGLE_ROW is the sysbench-oltp_point_select root. Caching it
      // alone is not enough because PK lookup happens inside JOIN::optimize
      // via read_const(); the caller in try_cache_plan must additionally
      // capture const-table shapes and the hit path must replay them via
      // replay_const_tables_for_plan_cache(). See plan_cache_clone.h.
      break;
    default:
      return nullptr;
  }

  AccessPath *dst = new (target) AccessPath;
  if (dst == nullptr) return nullptr;

  // Copy only the trusted shape bits explicitly. Do NOT whole-copy.
  dst->type = src->type;
  dst->count_examined_rows = src->count_examined_rows;
  dst->safe_for_rowid = src->safe_for_rowid;

  switch (src->type) {
    case AccessPath::TABLE_SCAN:
      dst->table_scan().table = src->table_scan().table;
      break;
    case AccessPath::INDEX_SCAN:
      dst->index_scan().table = src->index_scan().table;
      dst->index_scan().idx = src->index_scan().idx;
      dst->index_scan().use_order = src->index_scan().use_order;
      dst->index_scan().reverse = src->index_scan().reverse;
      break;
    case AccessPath::INDEX_RANGE_SCAN:
      if (clone_index_range_scan_payload(src, dst, target)) {
        return nullptr;
      }
      break;
    case AccessPath::FILTER:
      if (clone_filter_payload(src, dst, target, canonical_where_cond)) {
        return nullptr;
      }
      break;
    case AccessPath::FAKE_SINGLE_ROW:
      // Payload is a trivial POD: bool count_examined_rows, already copied
      // by the top-level assignment to dst->count_examined_rows above.
      // fake_single_row() exposes no further state.
      break;
    default:
      // Unreachable: filtered by the switch above.
      return nullptr;
  }

  reset_plan_cache_bookkeeping(dst);
  return dst;
}

/*
  Rebind Item_field::field and Item_field::result_field in a cached
  condition tree to the freshly-opened @a table.

  Preconditions:
    - Every leaf Item_field has fixed==true and a valid field_index (set by
      Item_field::set_field() at the original prepare/optimize time).
    - The Item tree lives on the PS stmt_arena and outlives the cache entry
      (guaranteed by invalidate_cached_plan() running before stmt_arena
      teardown).

  Returns true on failure (unexpected node type, out-of-range field index,
  nullptr Field in the fresh TABLE).
*/
bool rebind_condition_item_fields(Item *item, TABLE *table) {
  if (item == nullptr) return true;

  switch (item->type()) {
    case Item::FIELD_ITEM: {
      Item_field *f = down_cast<Item_field *>(item);
      const uint16 idx = f->field_index;
      if (idx == NO_FIELD_INDEX) return true;
      if (idx >= table->s->fields) return true;
      Field *new_field = table->field[idx];
      if (new_field == nullptr) return true;
      f->field = new_field;
      f->set_result_field(new_field);
      return false;
    }
    case Item::PARAM_ITEM:
    case Item::INT_ITEM:
    case Item::STRING_ITEM:
    case Item::DECIMAL_ITEM:
    case Item::REAL_ITEM:
    case Item::NULL_ITEM:
      return false;
    case Item::FUNC_ITEM: {
      Item_func *fn = down_cast<Item_func *>(item);
      const Item_func::Functype ft = fn->functype();
      if (ft != Item_func::EQ_FUNC && ft != Item_func::BETWEEN) return true;
      for (uint i = 0; i < fn->arg_count; ++i) {
        if (rebind_condition_item_fields(fn->arguments()[i], table)) {
          return true;
        }
      }
      return false;
    }
    default:
      return true;
  }
}

}  // namespace

AccessPath *clone_access_path_for_plan_cache(const AccessPath *src,
                                             MEM_ROOT *target,
                                             const Item *canonical_where_cond) {
  return clone_access_path_recursive(src, target, canonical_where_cond);
}

bool rebind_access_path_for_plan_cache(THD *thd, AccessPath *path,
                                       TABLE *table) {
  if (path == nullptr || table == nullptr || thd == nullptr) return true;

  switch (path->type) {
    case AccessPath::TABLE_SCAN:
      path->table_scan().table = table;
      return false;
    case AccessPath::INDEX_SCAN:
      path->index_scan().table = table;
      return false;
    case AccessPath::INDEX_RANGE_SCAN: {
      auto &p = path->index_range_scan();
      // CreateIteratorFromAccessPath() derives the TABLE* from
      // used_key_part[0].field->table (see join_optimizer/access_path.cc).
      // We therefore must rebind every Field* to the freshly-opened table
      // on every execute. Each cached KEY_PART still holds an old Field*
      // whose field_index() we use to relocate into the new TABLE::field[].
      for (unsigned i = 0; i < p.num_used_key_parts; ++i) {
        KEY_PART &kp = p.used_key_part[i];
        if (kp.field == nullptr) return true;
        const uint16 idx = kp.field->field_index();
        if (idx >= table->s->fields) return true;
        Field *new_field = table->field[idx];
        if (new_field == nullptr) return true;
        kp.field = new_field;
      }
      return false;
    }
    case AccessPath::FILTER: {
      auto &p = path->filter();
      if (rebind_access_path_for_plan_cache(thd, p.child, table)) return true;
      // Re-point Item_field leaves at the fresh TABLE. Item_field::cleanup
      // sets ::field = nullptr at end of each execute, so this rebind is
      // mandatory on every hit, not just the first one.
      if (rebind_condition_item_fields(p.condition, table)) return true;
      return false;
    }
    case AccessPath::FAKE_SINGLE_ROW:
      // Stateless leaf from the point of view of the AccessPath tree.
      // The actual row data is repopulated by
      // replay_const_tables_for_plan_cache() which the caller invokes
      // after this function returns.
      return false;
    default:
      return true;
  }
}

/* =========================================================================
   Phase D: FAKE_SINGLE_ROW + const-tables replay
   ========================================================================= */

bool capture_const_table_shapes_for_plan_cache(JOIN *join,
                                               Ps_plan_cache_entry *entry) {
  if (join == nullptr || entry == nullptr) return true;

  // Phase D v1: single-table only. Multi-const-table shapes are
  // theoretically supported (loop below is generic) but we haven't
  // validated them end-to-end for sysbench, so reject.
  if (join->const_tables == 0) return true;
  if (join->const_tables != join->primary_tables) return true;
  if (join->const_tables > 1) return true;

  const uint count = join->const_tables;
  auto *shapes =
      entry->mem_root.ArrayAlloc<Ps_plan_cache_entry::Const_table_shape>(
          count);
  if (shapes == nullptr) return true;

  // JOIN::optimize (via make_tmp_tables_info -> unplug_join_tabs) moves
  // JOIN_TAB state into JOIN::qep_tab[] and nulls out JOIN::best_ref.
  // At try_cache_plan time (post-execute), we therefore must read from
  // qep_tab. The const-folded tables occupy qep_tab[0 .. const_tables-1]
  // in final join order.
  if (join->qep_tab == nullptr) return true;

  for (uint k = 0; k < count; ++k) {
    auto &shape = shapes[k];
    QEP_TAB *qt = &join->qep_tab[k];
    TABLE *table = qt->table();
    if (table == nullptr) return true;
    Table_ref *tr = table->pos_in_table_list;
    if (tr == nullptr) return true;

    Index_lookup &ref = qt->ref();
    // A const-table JOIN_TAB always has a positive key number and at
    // least one key part; reject anything else defensively.
    if (ref.key < 0) return true;
    if (ref.key_parts == 0 || ref.key_parts > MAX_REF_PARTS) return true;
    if (ref.items == nullptr) return true;

    // Phase D v1 shape whitelist: only Item_param values (sysbench
    // point-select shape). Item_int/Item_string literals would fingerprint
    // redundantly but in practice the optimizer turns constant equality
    // into a direct handler::ha_index_read_map without involving
    // Index_lookup::items, so we never see them here.
    for (uint i = 0; i < ref.key_parts; ++i) {
      Item *val = ref.items[i];
      if (val == nullptr) return true;
      if (val->type() != Item::PARAM_ITEM) return true;
    }
    // Guarded conditions (subquery "switch off" triggers) are out of
    // scope; they only appear under IN/NOT-IN subquery plans which the
    // plan-cache top-level check already filters out, but double-check.
    if (ref.cond_guards != nullptr) {
      for (uint i = 0; i < ref.key_parts; ++i) {
        if (ref.cond_guards[i] != nullptr) return true;
      }
    }

    shape.table_ref = tr;
    shape.key_no = ref.key;
    shape.key_parts = ref.key_parts;
    shape.key_length = ref.key_length;
    shape.null_rejecting = ref.null_rejecting;
    shape.cond_guards_src = nullptr;

    shape.items = entry->mem_root.ArrayAlloc<Item *>(ref.key_parts);
    if (shape.items == nullptr) return true;
    for (uint i = 0; i < ref.key_parts; ++i) {
      shape.items[i] = ref.items[i];
    }
  }

  entry->const_table_shapes = shapes;
  entry->const_table_count = count;
  return false;
}

bool replay_const_tables_for_plan_cache(THD *thd,
                                        Ps_plan_cache_entry *entry) {
  if (thd == nullptr || entry == nullptr) return true;
  if (entry->const_table_count == 0) return false;  // nothing to replay
  if (entry->const_table_shapes == nullptr) return true;

  for (uint k = 0; k < entry->const_table_count; ++k) {
    const auto &shape = entry->const_table_shapes[k];
    if (shape.table_ref == nullptr) return true;
    TABLE *table = shape.table_ref->table;
    if (table == nullptr) return true;
    if (shape.key_no < 0) return true;
    if (static_cast<uint>(shape.key_no) >= table->s->keys) return true;

    // Build a fresh Index_lookup on thd->mem_root. This storage lives
    // until the execute's runtime arena is reclaimed; we never need to
    // revisit these allocations (read_const runs to completion before
    // returning).
    Index_lookup ref;
    if (init_ref(thd, shape.key_parts, shape.key_length, shape.key_no,
                 &ref)) {
      return true;
    }

    KEY *keyinfo = &table->key_info[shape.key_no];
    uchar *key_buff = ref.key_buff;
    for (uint i = 0; i < shape.key_parts; ++i) {
      KEY_PART_INFO *kp = &keyinfo->key_part[i];
      const bool nullable = kp->null_bit != 0;
      const bool null_rejecting =
          (shape.null_rejecting & ((key_part_map)1 << i)) != 0;

      Item *val = shape.items[i];
      if (val == nullptr) return true;

      // For Item_param, used_tables() == INNER_TABLE_BIT. init_ref_part
      // walks the "outer-ref-to-const" branch: it immediately invokes
      // store_key::copy() to pack the current parameter value into
      // key_buff, then sets ref.key_copy[i] = nullptr (unless the param
      // is currently NULL, in which case key_copy[i] stays set so
      // read_const()::impossible_null_ref() rejects the lookup). That is
      // exactly the semantics we want on every execute.
      if (init_ref_part(thd, i, val, /*cond_guard=*/nullptr, null_rejecting,
                        /*const_tables=*/0,
                        /*used_tables=*/val->used_tables(), nullable, kp,
                        key_buff, &ref)) {
        return true;
      }
      key_buff += kp->store_length;
    }

    // read_const() gates on !table->is_started(). PS execute reopens
    // TABLE afresh and should leave it in not-started state, but make
    // the invariant explicit: if a previous hit already populated
    // record[0], we still want to re-fetch with the new parameter value.
    table->set_not_started();

    const int err = read_const(table, &ref);
    if (err > 0) {
      // Handler error already reported via report_handler_error().
      return true;
    }
    // err == 0  : row found, record[0] populated.
    // err == -1 : no match, table marked null; FakeSingleRowIterator will
    //             emit a single null row, matching the non-cached
    //             JOIN::optimize behaviour for a missed const lookup.
  }
  return false;
}
