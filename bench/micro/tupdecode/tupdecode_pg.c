/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * tupdecode_pg.c -- the time PostgreSQL's own code takes to deform the
 * tuples of tupdecode.cc: an extension's function, which ../tupdecode.sh
 * builds and calls.
 *
 * tupdecode(name, n) lays 100,000 heap tuples of 100 columns end to end
 * in memory, reads the first n columns of each through a slot, and gives
 * tupdecode.cc's line: PostgreSQL's executor reads no column alone.
 */

#include "postgres.h"

#include "access/htup_details.h"
#include "catalog/pg_type_d.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "portability/instr_time.h"
#include "utils/builtins.h"

PG_MODULE_MAGIC;

#define NROWS 100000
#define NCOLS 100
#define PASSES 40
/* More than a tuple of any of the tables takes. */
#define MAX_ROW 1000

PG_FUNCTION_INFO_V1(tupdecode);

/* The type of column g, from 1, of table shape, as in tupdecode.cc. */
static Oid
type_of(char shape, int g)
{
	static const Oid cycle[] = {INT4OID, INT8OID, TEXTOID, BOOLOID, INT8OID};

	if (shape == 't')
		return g % 10 == 5 ? TEXTOID : INT4OID;
	return shape == 'm' && g > 1 ? cycle[g % 5] : INT4OID;
}

/* Time a table's decode; see the top. */
Datum
tupdecode(PG_FUNCTION_ARGS)
{
	char	   *table = text_to_cstring(PG_GETARG_TEXT_PP(0));
	int			n = PG_GETARG_INT32(1);
	TupleDesc	desc = CreateTemplateTupleDesc(NCOLS);
	Datum		datums[NCOLS];
	bool		isnull[NCOLS];
	HeapTupleData *rows = MemoryContextAllocHuge(CurrentMemoryContext,
												 sizeof(HeapTupleData) * NROWS);
	char	   *arena = MemoryContextAllocHuge(CurrentMemoryContext,
											   (Size) MAX_ROW * NROWS);
	Size		used = 0;
	double		best = 1e18;
	long		sum = 0;
	TupleTableSlot *slot;

	/* 1. The columns, and the rows end to end. */
	for (int g = 1; g <= NCOLS; g++)
		TupleDescInitEntry(desc, g, "c", type_of(table[0], g), -1, 0);
	for (int r = 1; r <= NROWS; r++)
	{
		text	   *value = cstring_to_text(psprintf("abcdefgh%d", r));
		HeapTuple	tuple;

		for (int g = 1; g <= NCOLS; g++)
		{
			Oid			type = type_of(table[0], g);

			isnull[g - 1] = table[0] == 'n' && g % 2 == 1 && g > 1;
			datums[g - 1] = type == TEXTOID ? PointerGetDatum(value)
				: type == BOOLOID ? BoolGetDatum(true) : Int32GetDatum(r + g);
		}
		tuple = heap_form_tuple(desc, datums, isnull);
		if (tuple->t_len > MAX_ROW)
			elog(ERROR, "a row of %u bytes", tuple->t_len);
		rows[r - 1] = *tuple;
		rows[r - 1].t_data = (HeapTupleHeader) (arena + used);
		memcpy(arena + used, tuple->t_data, tuple->t_len);
		used += MAXALIGN(tuple->t_len);
		heap_freetuple(tuple);
	}
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsHeapTuple);
	/* 2. The first n columns of each. */
	for (int pass = 0; pass < PASSES; pass++)
	{
		instr_time	start,
					end;

		sum = 0;
		INSTR_TIME_SET_CURRENT(start);
		for (int r = 0; r < NROWS; r++)
		{
			ExecStoreHeapTuple(&rows[r], slot, false);
			slot_getsomeattrs(slot, n);
			sum += DatumGetInt32(slot->tts_values[n - 1]);
		}
		INSTR_TIME_SET_CURRENT(end);
		INSTR_TIME_SUBTRACT(end, start);
		best = Min(best, INSTR_TIME_GET_DOUBLE(end) * 1e9);
	}
	PG_RETURN_TEXT_P(cstring_to_text(psprintf("postgres %s %d first %.1f %zu %ld",
											  table, n, best / NROWS,
											  used / NROWS, sum)));
}
