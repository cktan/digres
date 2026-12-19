/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef DG_FX_SCAN_H
#define DG_FX_SCAN_H

struct PlannerInfo;
struct RelOptInfo;

/* Offer the fx path for an aggregate of columns of fixed-width types, grouped
 * by one or not, and make it the only path: a query of a column store table
 * alone always runs on fx. */
void dg_add_fx_path(PlannerInfo *root, RelOptInfo *input, RelOptInfo *grouped);

#endif
