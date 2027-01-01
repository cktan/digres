# TY_REPORT: remaining work in `ty/`

This list covers the review at `aa62cf48`, checked again at
`485813cb`. [ISSUE.md](ISSUE.md) tracks costs in 2.30 and
2.47–2.48, API changes in 7.16–7.20 and tests in 8.10–8.14.

## Performance

- **Chunk builds.** Building a chunk of 10,000 distinct `int4`
  values took 562 ns per value at `aa62cf48` (issue 2.30).
  Compare a fixed-width path with the current string sorts.
  Stop building a dictionary once it cannot save space.
  Pack bits a word at a time and check for identical bytes.
- **Exact filters.** `filter_may_hold()` copies keys into strings
  and repeats the search for each value in an `IN` list.
- **Byte strings.** Compare `tyr_bytea_position()` with the skip
  table that the text search uses.

## API

- Give hosts one way to read the reason, detail and hint for
  an error. Keep the row number for vector errors.
- Provide default hooks for time zones and date formats.
  Separate date arithmetic from text conversion in the headers.
- Use enums for units, styles and field order. Use `bool` for
  flags such as the two that `ty_bpchar_fit()` takes.
- Separate inline helpers from public operations. Review exports
  with no known host before removing any.
- Let a host estimate the memory that `ty_run_new()` will need
  for a program and a batch size.

## Missing tests

- Keep the SQL comparisons with PostgreSQL and between the row
  and column stores. Run them nightly and record the seed.
- Compare `numeric` results with exact fractions. Cover scalar
  decimal comparisons in the expression engine.
- Test concurrent time zone lookups while another thread uses
  a zone it found earlier.
- Check every error name through `TY_ERR_LAST`. Test allocation
  failure at the exact size limit of `ty_vl_new()`.
- Test Unicode predicates, regression state merges, cube roots
  of special values and number formatting directly in ty.
