/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef DG_FX_SCAN_H
#define DG_FX_SCAN_H

struct AggClauseCosts;
struct PlannerInfo;
struct RelOptInfo;

/* Offer the fx path for an aggregate of columns of fixed-width types, grouped
 * by some of them or not, of one column store table or of two joined.
 * agg_costs and num_groups are the planner's, for its own paths of the
 * aggregate. The path mostly costs less than those, as it does the same work
 * on the same scan for less, and then the query runs on fx. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped,
                    const AggClauseCosts *agg_costs, double num_groups);

#endif
