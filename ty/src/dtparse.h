/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * dtparse.h -- what the tests see of dtparse.cc, and no host does.
 */
#ifndef TY_SRC_DTPARSE_H
#define TY_SRC_DTPARSE_H

#include "ty_datetime.h"

/* ty_datetime_part_unit(), from the tables of words only: the tests compare
 * the two. */
int ty_datetime_part_unit_slow(const char *lowtoken, bool epoch_only,
                               ty_unit_t *code);

#endif /* TY_SRC_DTPARSE_H */
