/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fx_tree.cc -- a tree of plans and joins: the check that its nodes fit each
 * other, and the open of each over its kids.
 */
#include <new>

#include "fx.h"
#include "fx_internal.h"

namespace {

/* Holds a source until fx_open or fx_join_open takes it, and closes it if an
 * error comes first. */
struct held_source_t {
  fx_source_t src{};

  held_source_t() = default;
  held_source_t(const held_source_t &) = delete;
  ~held_source_t() {
    if (nullptr != src.close)
      src.close(src.ctx);
  }

  /* Give the source up: this no longer closes it. */
  fx_source_t release() {
    const fx_source_t given = src;
    src = {};
    return given;
  }
};

/* The open of a tree: the host's sources, of which the first next are taken,
 * and the share of the memory. It closes the sources that no node took. */
struct opener_t {
  const fx_tree_env_t &env;
  const std::vector<fx_source_t> &sources;
  size_t next = 0;
  uint64_t share = 0;

  ~opener_t() {
    for (; next < sources.size(); ++next) {
      if (nullptr != sources[next].close)
        sources[next].close(sources[next].ctx);
    }
  }
};

/* What a tree needs of the host and of the memory. */
struct needs_t {
  size_t sources = 0;
  uint64_t keepers = 0; /* the nodes that keep rows: joins, and plans by key */
};

/* Give p, a plan or a join, what the host set for the tree, and limit bytes of
 * memory. */
template <class P>
void set_env(P &p, const fx_tree_env_t &env, uint64_t limit) {
  p.memory_limit = limit;
  p.spill = env.spill;
  p.cancel = env.cancel;
}

/* Check the node t and those under it, as they are to run: with env, and not
 * what t holds of it. Give the types of its columns. */
int check_node(const fx_tree_t &t, const fx_tree_env_t &env, needs_t &needs,
               std::vector<fx_type_t> &types) {
  const size_t kids = FX_TREE_SOURCE == t.kind ? 0
                      : FX_TREE_PLAN == t.kind ? 1
                      : FX_TREE_JOIN == t.kind ? 2
                                               : SIZE_MAX;
  if (SIZE_MAX == kids)
    return fx_set_error(FX_ERR_INVALID, "a tree has a node of no known kind");
  if (kids != t.kids.size())
    return fx_set_error(FX_ERR_INVALID,
                        "a source has no kid, a plan one, and a join two");
  std::vector<fx_type_t> in[2];
  for (size_t i = 0; i < kids; ++i) {
    if (0 != check_node(t.kids[i], env, needs, in[i]))
      return -1;
  }
  switch (t.kind) {
  case FX_TREE_SOURCE:
    ++needs.sources;
    types = t.columns;
    return 0;
  case FX_TREE_PLAN: {
    if (in[0] != t.plan.columns)
      return fx_set_error(FX_ERR_INVALID,
                          "a plan's columns are not those its input gives");
    needs.keepers += !t.plan.group_cols.empty();
    fx_plan_t plan = t.plan;
    set_env(plan, env, env.memory_limit);
    return fx_result_types(plan, types);
  }
  case FX_TREE_JOIN: {
    if (in[0] != t.join.probe_columns || in[1] != t.join.build_columns)
      return fx_set_error(FX_ERR_INVALID,
                          "a join's columns are not those its sides give");
    ++needs.keepers;
    fx_join_plan_t plan = t.join;
    set_env(plan, env, env.memory_limit);
    return fx_join_result_types(plan, types);
  }
  }
  return -1;
}

int open_node(const fx_tree_t &t, opener_t &o, fx_source_t &out);

/* Open the plan t over its kid. */
int open_plan(const fx_tree_t &t, opener_t &o, fx_exec_t *&out) {
  fx_plan_t plan = t.plan;
  set_env(plan, o.env, o.share);
  held_source_t in;
  if (0 != open_node(t.kids[0], o, in.src))
    return -1;
  return fx_open(plan, in.release(), out);
}

/* Open the node t, and give its rows as a source. */
int open_node(const fx_tree_t &t, opener_t &o, fx_source_t &out) {
  if (FX_TREE_SOURCE == t.kind) {
    out = o.sources[o.next++];
    return 0;
  }
  if (FX_TREE_PLAN == t.kind) {
    fx_exec_t *exec = nullptr;
    if (0 != open_plan(t, o, exec))
      return -1;
    out = fx_exec_source(exec, t.stats);
    return 0;
  }
  fx_join_plan_t plan = t.join;
  set_env(plan, o.env, o.share);
  held_source_t probe, build;
  if (0 != open_node(t.kids[0], o, probe.src) ||
      0 != open_node(t.kids[1], o, build.src))
    return -1;
  fx_join_t *join = nullptr;
  if (0 != fx_join_open(plan, build.release(), probe.release(), join))
    return -1;
  out = fx_join_source(join, t.stats);
  return 0;
}

} // namespace

/*
 * Check a tree, and open it over its sources.
 * 1. Check each node with its kids, before any source is taken.
 * 2. Divide the memory among the nodes that keep rows.
 * 3. Open the nodes, each after its kids. A failure closes the sources taken
 *    with the nodes that have them, and the opener closes the others.
 */
int fx_tree_open(const fx_tree_t &tree, const fx_tree_env_t &env,
                 const std::vector<fx_source_t> &sources, fx_exec_t *&out) {
  opener_t o{env, sources};
  try {
    // 1.
    needs_t needs;
    std::vector<fx_type_t> ignored;
    if (0 != check_node(tree, env, needs, ignored))
      return -1;
    if (FX_TREE_PLAN != tree.kind)
      return fx_set_error(FX_ERR_INVALID, "the root of a tree is a plan");
    if (needs.sources != sources.size())
      return fx_set_error(FX_ERR_INVALID,
                          "a tree has one source for each of its leaves");

    // 2.
    o.share =
        needs.keepers > 1 ? env.memory_limit / needs.keepers : env.memory_limit;

    // 3.
    return open_plan(tree, o, out);
  } catch (const std::bad_alloc &) {
    return fx_set_error(FX_ERR_NOMEM, "out of memory");
  } catch (...) {
    return fx_set_error(FX_ERR_INTERNAL, "an exception inside fx");
  }
}
