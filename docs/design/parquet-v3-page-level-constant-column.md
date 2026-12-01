---
description: 'Design of the per-subgroup (page-level) constant-column optimization in the Parquet v3 reader.'
sidebarTitle: 'Parquet v3 page-level constants'
slug: /design/parquet-v3-page-level-constant-column
title: 'Parquet v3: page-level constant-column detection'
doc_type: 'reference'
---

# Parquet v3: per-subgroup (page-level) constant-column detection {#parquet-v3-per-subgroup-page-level-constant-column-detection}

## Motivation {#motivation}

The current constant-column optimization (`detectConstantColumn`) fires only when a whole
Parquet **column chunk** is single-valued (footer `min == max`, no nulls). Data that is sorted or
clustered on a column is often constant over long **runs of pages** without the whole row group
being constant, so chunk-level detection misses it.

Parquet's **Column Index** stores per-page `min_values` / `max_values` / `null_pages` /
`null_counts`. The v3 reader already loads and parses it (`applyColumnIndex`) for predicate
push-down, so per-page "is this page constant?" is available at zero extra I/O. This lets us mark a
column constant for the row range of an individual **row subgroup** (the unit that becomes one
output `Chunk`) and materialize it as a `ColumnConst`, skipping the covered pages' reads and decode.

## Tiers (both kept) {#tiers-both-kept}

| Tier | Source | Always present? | Exact flag? | Granularity |
|------|--------|-----------------|-------------|-------------|
| 1 (existing) | footer `ColumnMetaData.statistics` | yes | yes (`is_min_value_exact`) | whole chunk |
| 2 (this doc) | Column Index (per page) | no (optional) | no (not needed, see Guardrails) | per subgroup |

Tier 1 stays the always-on baseline. Tier 2 is opportunistic: only when the Column Index is already
loaded (or force-loaded, see below), only for chunks tier 1 did not already mark constant. Both tiers
cover `BYTE_ARRAY` / `FIXED_LEN_BYTE_ARRAY` strings, but neither applies `min == max` to floating-point
types (see Guardrails).

## Key decision: do NOT change subgroup sizing {#key-decision-do-not-change-subgroup-sizing}

Aligning subgroups to page boundaries would fragment the block stream into many tiny chunks
(pages are far smaller than a row group), and a subgroup carries all columns so its size is bounded
by the non-constant columns anyway. Instead, keep subgroup boundaries exactly as today and do
**per-subgroup, per-column** detection: a column is constant for a subgroup iff every Column-Index
page overlapping the subgroup's row range is constant with the *same* value (or every such page is
`null_pages`). Chunk count is unchanged; we just catch subgroups that sit inside a constant run.

## Phases {#phases}

- **Phase 0** — retain per-page constant info. `applyColumnIndex` currently discards the parsed
  `parq::ColumnIndex`. Keep a compact per-page summary on `ColumnChunk` (value + `is_const` +
  `all_null`), plus the page→`first_row_index` map already in the Offset Index. Populate only for
  eligible types.
- **Phase 1** — `detectConstantSubchunk(column, column_info, [start_row, end_row))`: scan the pages
  overlapping the range; return constant + value when all are `is_const` and share one value;
  all-null when all are `null_pages`.
- **Phase 2** — call it in `intersectColumnIndexResultsAndInitSubgroups` for each subgroup /
  primitive column that tier 1 didn't already mark constant; set `subchunk.is_constant` /
  `is_all_null` / `constant_value` (the same fields `decodePrimitiveColumn` propagates).
  `formOutputColumn` needs no change (already emits `ColumnConst`).
- **Phase 3** — skip work for constant subchunks: `decodePrimitiveColumn` skips decode on
  `subchunk.is_constant`; `determinePagesToPrefetch` skips fetching a page only when it is constant
  in **every** subgroup that overlaps it.
- **Phase 4** — stateless tests (page-run constant, all-null-per-page, string truncation guard,
  `GROUP BY` correctness), with a new `ParquetConstantColumnSubchunks` ProfileEvent to prove tier 2
  fired.
- **Phase 5** — ProfileEvents comparison on clustered data: expect further `S3GetObject` /
  `ParquetFetchWaitTimeMicroseconds` drops with chunk count unchanged.

## Optional force-load {#optional-force-load}

By default tier 2 only uses the Column Index when it is already loaded (columns with a predicate
push-down). `input_format_parquet_use_column_index_for_constant_columns` (default off) extends it:
the Column Index (+ Offset Index) is force-loaded for eligible read columns that have no predicate,
so tier 2 can also fire on them. Cost is a small extra read of the (tiny, tail-contiguous, coalesced)
index; worthwhile mainly for sorted / low-cardinality columns. `applyColumnIndex` records per-page
constant info but skips predicate pruning when the column has no condition. A future `auto` mode
could gate this on footer signals (row-group `sorting_columns`, low compressed-bytes-per-value,
dictionary encoding stats) instead of an all-or-nothing switch.

The force-load is an explicit opt-in, so it does not honor `input_format_parquet_use_offset_index` or
`input_format_parquet_page_filter_push_down`: the Offset Index and Column Index are read for eligible
columns even when those are disabled. A malformed Column Index then fails the query even for a column
with no predicate; the error message names `input_format_parquet_use_column_index_for_constant_columns`
(and `input_format_parquet_page_filter_push_down` if a predicate also uses the index) as the setting to
turn off.

## Cast safety (future-proofing) {#cast-safety-future-proofing}

The optimization only fires when the stats decoder needs no value-transforming conversion
(`SchemaConverter` sets `allow_stats` accordingly), so today `input_type == output_type` for every
constant column and no cast is applied. To keep the constant path correct if `allow_stats` is ever
generalized to allow transforming casts, `formOutputColumn` builds the single-value constant in
`input_type` and runs the same `castColumn` the per-row decode uses when `needs_cast` is set - a
no-op today, O(1) on the `ColumnConst`, and it preserves const-ness. The all-null constant is
synthesized directly in the output domain (Null / output default), so it is not cast. The mixed fill
already goes through the normal `formOutputColumn` cast, so it is future-safe too. This does not
touch the `allow_stats` decision itself.

## Guardrails {#guardrails}

- All types with a total order, including `BYTE_ARRAY` / `FIXED_LEN_BYTE_ARRAY` strings. No
  truncation guard is needed for the `min == max` case: statistics/Column-Index bounds are always
  valid (`min <= every value <= max`) and truncation only widens them, so `min == max` proves a
  single exact value (a truncated or multi-valued page yields `min < max`). This holds at both the
  chunk level (tier 1) and per page (tier 2), so neither needs the `is_*_value_exact` flag.
- Not applied to `Float32` / `Float64` by `min == max`: floating-point has no total order. NaN is
  excluded from the statistics (a chunk of `[1.0, NaN]` has `min == max == 1.0`), and `+0.0` and
  `-0.0` compare equal (a page of `+0.0` values has `min = -0.0`, `max = +0.0` per the Parquet
  spec, but would materialize as `-0.0`). Float columns are decoded normally unless the chunk or
  page is all-null, which does not depend on `min` / `max`.
- Gate on the existing `input_format_parquet_use_constant_column_optimization` setting; the
  force-load above is additionally gated by
  `input_format_parquet_use_column_index_for_constant_columns`.
- Not applied when `input_format_parquet_verify_checksums` is enabled (its default). A constant
  chunk or subchunk is materialized without reading its data pages, so their page checksums would
  never be verified. With verification requested, such chunks are decoded normally, and the
  optimization applies only when verification is turned off.
- Partial-page subgroup boundaries are fine: a partial overlap of a constant page still yields that
  value, as long as every overlapping page is constant with the shared value.

## Mixed-topology fill (Approach B) — implemented, default off {#mixed-topology-fill-approach-b-implemented-default-off}

`input_format_parquet_fill_constant_pages` handles constant runs *shorter* than / straddling a
subgroup: `fillConstantPagesAndDecodeRest` fills single-value pages from the Column Index and decodes
only the varying ones, and `determinePagesToPrefetch` skips prefetching the filled pages (a page
shared with a subgroup that decodes it normally is still fetched — `willFillConstantPages` is
deterministic so both paths agree). The fill walks the rows that pass the filter (`row_subgroup.filter`), so it works under PREWHERE /
row-level filters and page-pruning predicates too - it produces exactly `rows_pass` values for any
filter, and because the decision no longer depends on `rows_pass` it is identical at prefetch time
and decode time (so the prefetch-skip can never drop a page the decode needs). All-null pages are
filled (nulls via the compact values + null map + `expand` path, or the output default under
`null_as_default`); a subgroup with an all-null page falls back only when the output can represent
neither null nor a default. The one remaining gate is `needs_cast`: the fill writes the Column Index
value into the `decoded_type` column, valid only when no post-decode cast applies. An all-null page is
filled only when the footer statistics allow nulls (a null map exists); a Column Index that contradicts
the footer (`null_count = 0` but an all-null page) is not trusted, and the page goes through the normal
decode path, which reports the inconsistency. Experimental, off by default.
