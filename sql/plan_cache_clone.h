#ifndef PLAN_CACHE_CLONE_H
#define PLAN_CACHE_CLONE_H
/*
   Plan cache helpers: deep-clone and rebind whitelisted AccessPath nodes.

   White list (see Session Plan Cache Spec):
     - AccessPath::TABLE_SCAN       (V1)
     - AccessPath::INDEX_SCAN       (V1)
     - AccessPath::INDEX_RANGE_SCAN (V2 phase A)
     - AccessPath::FILTER           (V2 phase B, stmt-arena-stable)
     - AccessPath::FAKE_SINGLE_ROW  (V2 phase D, const-tables replay)

   Any other AccessPath::Type is rejected (returns nullptr).

   Phase D (FAKE_SINGLE_ROW, sysbench oltp_point_select):
     The root AccessPath for a fully-const-folded plan is FAKE_SINGLE_ROW
     and the actual PK lookup happens inside JOIN::optimize via
     read_const(), populating TABLE::record[0] before AccessPath creation.
     Plan-cache hits bypass JOIN::optimize, so we additionally snapshot
     each const JOIN_TAB's Index_lookup shape at insert time (stored in
     Ps_plan_cache_entry::const_table_shapes) and replay read_const() on
     every hit via replay_const_tables_for_plan_cache().

   INDEX_RANGE_SCAN notes:
     - QUICK_RANGE::min_key / max_key buffers are deep-copied into @a target
       via QUICK_RANGE(mem_root, ...) ctor.
     - KEY_PART elements are memcpy'd; their Field* pointers are rebound to
       the freshly-opened TABLE on every execute via
       rebind_access_path_for_plan_cache().

   FILTER notes (V2 Phase B):
     We DO NOT deep-clone the condition Item tree. Instead we accept a
     FILTER node only if its condition pointer is literally the Query_block
     stmt-arena WHERE tree that the parser emitted (pointer equality against
     @a canonical_where_cond). Rationale: the optimizer's optimize_cond()
     and constant folding may rebuild Item nodes on thd->mem_root (runtime
     arena) which then dangle after execute. If the optimizer DID rewrite,
     the pointer won't match and we reject. If it did NOT rewrite, the Item
     tree lives on the PS stmt_arena whose lifetime is a superset of the
     cache entry's lifetime, so a shallow pointer copy is safe.

     We further restrict the condition shape to a tight whitelist (see
     is_condition_shape_supported in the .cc file) so that even a pointer
     match plus a later in-place mutation into an unsupported shape would
     be caught at insert time.

     On every execute (cache hit), rebind_access_path_for_plan_cache()
     walks the cached condition tree and re-points Item_field::field and
     Item_field::result_field at the freshly-opened TABLE::field[] using
     Item_field::field_index as the stable identifier. This is needed
     because Item_field::cleanup() nulls `field` at end of each execute.

     ICP condition (inside INDEX_RANGE_SCAN itself) and materialized
     subqueries are still out of scope.
     See 01.Inbox/2026-04-23 phase-b-filter-shallow-copy findings.md for
     the failed deep-clone attempt history.
*/

class Item;
class JOIN;
class THD;
struct AccessPath;
struct MEM_ROOT;
struct Ps_plan_cache_entry;
struct TABLE;

/**
  Deep-clone a whitelisted root AccessPath onto @a target MEM_ROOT.

  The clone has cost/row estimates reset to "unknown" sentinels, no
  iterator, no secondary_engine_data, and cleared filter_predicates /
  delayed_predicates bitsets. Cost bookkeeping is the caller's job.

  @param src                   Source AccessPath (must be an optimized root).
  @param target                MEM_ROOT that should own all newly allocated
                               storage.
  @param canonical_where_cond  The Query_block's stmt-arena WHERE condition
                               pointer at try_cache_plan time. When @a src
                               is (or wraps) an AccessPath::FILTER, its
                               condition must pointer-equal this argument,
                               otherwise the clone is rejected. Pass
                               nullptr to forbid FILTER entirely.

  @return Newly-allocated clone, or nullptr if type is outside the white
          list, shape is unsupported, or allocation failed.
*/
AccessPath *clone_access_path_for_plan_cache(const AccessPath *src,
                                             MEM_ROOT *target,
                                             const Item *canonical_where_cond);

/**
  Rebind the cloned AccessPath to the runtime TABLE object of the current
  execution (cached TABLE* pointer is from the session that inserted the
  entry, so we must always re-point it before running).

  For FILTER-rooted clones, also re-points Item_field::field /
  Item_field::result_field in the cached condition tree to the fresh
  TABLE::field[] array via Item_field::field_index.

  @param thd    THD for the current execute (reserved for future phases
                that must allocate on thd->mem_root during rebind).
  @param path   A cloned AccessPath sitting on the plan-cache MEM_ROOT.
  @param table  The fresh TABLE* obtained from Table_ref::table in the
                current execution.

  @return true on failure (unexpected node type, missing field index,
          nullptr where not allowed), false on success.
*/
bool rebind_access_path_for_plan_cache(THD *thd, AccessPath *path,
                                       TABLE *table);

/**
  Phase D capture helper. Called from Prepared_statement::try_cache_plan
  after a successful clone of a FAKE_SINGLE_ROW root. Walks @a join's
  const JOIN_TABs (best_ref[0 .. const_tables-1]) and snapshots each
  Index_lookup shape into @a entry->const_table_shapes on @a entry->mem_root.

  The Phase D v1 shape whitelist accepts only:
    * exactly one const table (const_tables == primary_tables == 1),
    * every Index_lookup::items[i] is a PS Item_param,
    * no guarded conditions (cond_guards all null).

  Returns true on any unsupported shape or allocation failure. Caller
  must then treat the cache entry as rejected.
*/
bool capture_const_table_shapes_for_plan_cache(JOIN *join,
                                               Ps_plan_cache_entry *entry);

/**
  Phase D replay helper. Called on every cache hit, AFTER
  rebind_access_path_for_plan_cache(). For each captured shape:
    1. allocates a fresh Index_lookup on thd->mem_root via init_ref +
       init_ref_part (packing the current Item_param values into the key
       buffer),
    2. invokes read_const() to populate TABLE::record[0] on the freshly
       opened const table.

  A read_const() miss (-1) sets the table's null-row flag, which
  FakeSingleRowIterator then emits as a single all-null output row —
  matching the non-cached JOIN::optimize fallback for const tables that
  fail to match a row.

  Returns true on hard failure (handler error, invalid shape on the
  fresh TABLE, allocation failure). Caller must invalidate the entry on
  failure.
*/
bool replay_const_tables_for_plan_cache(THD *thd,
                                        Ps_plan_cache_entry *entry);

#endif  // PLAN_CACHE_CLONE_H
