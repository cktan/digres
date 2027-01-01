# FX_REPORT: remaining work in `fx/`

This list covers the review at `aa62cf48`, checked again at
`485813cb`. [ISSUE.md](ISSUE.md) tracks costs in 2.43–2.46,
API changes in 7.9–7.15 and tests in 8.5–8.9.

## Performance and memory

- **Spill files.** `pack()` and `reader_next()` copy one field
  at a time. Measure the cost of copying by column instead.
- **Hot keys.** A semi or anti join writes rows with the same
  key to spill files twice before it detects a frequent key.
- **Batch processing.** `run_filter()` and `run_calcs()` allocate
  argument lists for each batch. `aggregate_batch()` merges the
  same flags for each aggregate that reads a column.
- **Batch size.** Compare batches of 2,048 and 10,000 rows.
  Measure when it pays to gather only the rows that pass a
  filter. The current threshold is one row in 16.

## API

- Let an operator supply batches directly to the next operator.
  Today digres uses `fx_feed_next()` to adapt each result.
- Define one plan tree and text format for pipelines and joins.
  The current text format cannot express a join.
- Check filters during plan compilation. Report errors at the
  position in the caller's text. Today `fx_open()` compiles the
  filter and reports positions in generated text.
- Add a cancellation check to plans with spilling disabled.
- Let the plan own the spill directory and prefix strings.
- Document that each Boolean value in a batch must be 0 or 1.
- Expose row counts, group counts, spill bytes and spill depth
  to `EXPLAIN ANALYZE`.

## Missing tests

- Compare random plans against a simple loop. Vary filters,
  calculations, aggregates, keys, batch sizes and memory limits.
  Include nulls, deleted rows and dictionary columns.
- Test `min`, `max` and `count` on `int8` without a group key.
  Check that fx skips an unused calculation.
- Test Boolean join keys and rejection of decimal join keys.
  Return a full batch of unmatched build rows in an outer join.
- Check invalid batch sizes, mismatched column lengths and
  dictionaries without codes in both pipelines and joins.
- Check duplicate filters, empty output lists, unknown clauses
  and aggregates with two arguments. Verify `fx_errname()` for
  every error code.
- Test the spill depth limit with a lower limit in the test.
  Run two threads that spill to the same directory.
