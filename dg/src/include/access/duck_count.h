/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#ifndef DG_DUCK_COUNT_H
#define DG_DUCK_COUNT_H

struct PlannerInfo;
struct RelOptInfo;

void dg_add_duck_count_path(PlannerInfo *root, RelOptInfo *input,
                            RelOptInfo *grouped);

#endif
