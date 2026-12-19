/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef DG_FX_SCAN_H
#define DG_FX_SCAN_H

struct PlannerInfo;
struct RelOptInfo;

/* Offer the fx path for an aggregate of one int4 column, grouped by it or
 * not, when digres.fx is on. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped);

#endif
