/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * ty_chunk.h -- the chunk: the values of one type, in order, as one
 * immutable run of bytes, with its statistics and its filter
 * (DESIGN.md section 27). ty builds, checks and reads the bytes; the
 * host stores them.
 *
 * ty knows no column or table, and has no collation but C. The host gives:
 * the type's width, a function that makes a value's key, the keys of
 * NaN and the infinities, and the version of the keys' order. A key is
 * bytes whose memcmp order is the order of the values.
 *
 * A function returning int returns 0 on success and -1 with ty's error
 * set, unless it says otherwise. No C++ exception leaves it.
 */
#ifndef TY_CHUNK_H
#define TY_CHUNK_H

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ty.h"

/*
 * A varlena type's value may be a pointer to a value kept outside the
 * chunk: TY_CHUNK_PTR_MARK, then TY_CHUNK_EXT_TAG, then the host's
 * bytes, TY_CHUNK_EXT_LEN in all. ty keeps it and hands it back, and
 * reads no more of it. A value that begins with the mark and another
 * tag is refused.
 */
constexpr char TY_CHUNK_PTR_MARK = '\x01';
constexpr uint8_t TY_CHUNK_EXT_TAG = 0x41;
constexpr size_t TY_CHUNK_EXT_LEN = 31;

/* Min and max are cut to this many bytes. */
constexpr size_t TY_CHUNK_MINMAX_MAX = 32;

/*
 * A chunk file holds at most this many rows: sm's row group. Every
 * build reads a chunk up to it, so a debug build opens what a release
 * build wrote. A dictionary has no more values than its chunk has
 * rows, so a code fits 16 bits.
 */
constexpr uint32_t TY_CHUNK_READ_MAX = 10000;

/* A chunk is built with at most this many rows: fewer in a debug build,
 * so that its tests reach the limit. */
#ifdef NDEBUG
constexpr uint32_t TY_CHUNK_ITEM_MAX = TY_CHUNK_READ_MAX;
#else
constexpr uint32_t TY_CHUNK_ITEM_MAX = 1024;
#endif
static_assert(TY_CHUNK_READ_MAX <= 65536, "a code is a uint16_t");
static_assert(TY_CHUNK_ITEM_MAX <= 65536, "a code is a uint16_t");

/* The type of a chunk's values: all that reading one needs. */
typedef struct {
  int16_t len;  /* bytes a value: 1, 2, 4, 8, 16 or 64; -1: a varlena */
  bool integer; /* a signed integer of 2, 4 or 8 bytes: delta encodes it */
} ty_chunk_type_t;

/*
 * Append the key of value to key, or return -1 with the host's error
 * set. value is a fixed type's bytes, or a varlena's data with no
 * header. ctx is the host's.
 */
typedef int (*ty_chunk_key_fn)(const void *ctx, std::string_view value,
                               std::string &key);

/* What the host says of the values it builds or prunes. */
typedef struct {
  ty_chunk_type_t type;
  ty_chunk_key_fn key;
  const void *ctx; /* key's */
  /* The keys of NaN and the infinities; empty where the type has none. */
  std::string_view nan, pos_inf, neg_inf;
  /* The version of the keys' order; empty if it never changes. */
  std::string_view key_version;
} ty_chunk_desc_t;

/*
 * One value: a fixed type's bytes, a whole varlena, header included, or
 * null. For an external pointer the caller gives the key and hash of the
 * value it stands for: the pointer has none.
 */
typedef struct {
  std::string_view datum;
  bool isnull = false;
  std::string_view key{}; /* a pointer's: cut to TY_CHUNK_MINMAX_MAX */
  uint64_t hash = 0;      /* a pointer's: ty_chunk_key_hash of its whole key */
} ty_chunk_value_t;

/*
 * A chunk's statistics, its zonemap. min and max are keys of the finite
 * values, cut to TY_CHUNK_MINMAX_MAX bytes; both empty when there is no
 * finite value. NaN and the infinities are in the flags.
 */
typedef struct {
  uint32_t rows = 0;
  uint32_t nulls = 0;
  uint32_t distinct = 0; /* distinct non-null keys */
  std::string min, max;
  bool min_cut = false; /* min is a prefix of the true min */
  bool max_cut = false; /* max is a prefix of the true max */
  bool has_nan = false;
  bool has_pos_inf = false;
  bool has_neg_inf = false;
  /*
   * The rows that are NaN, infinity and minus infinity, as the flags
   * above say whether there are any. A flag with a count of 0 is a chunk
   * written before the counts: they are not known. Written only when a
   * count is not 0.
   */
  uint32_t nan_rows = 0;
  uint32_t pos_inf_rows = 0;
  uint32_t neg_inf_rows = 0;
  bool sorted = false; /* non-null keys ascend, row by row */
  std::string key_version;
} ty_chunk_stats_t;

/* The width of a chunk's sketch (ty_hll.h): 1,024 registers. */
constexpr int TY_CHUNK_SKETCH_WIDTH = 10;

/* What ty_chunk_build makes. */
typedef struct {
  std::string file;   /* the chunk */
  std::string filter; /* its filter, for ty_chunk_may_match: not in file */
  /*
   * Its distinct non-null values, as ty_hll_pack packs them: of each, the
   * top 32 bits of ty_chunk_key_hash. Sketches of chunks whose keys have
   * one version of their order merge (ty_hll_merge).
   */
  std::string sketch;
  ty_chunk_stats_t stats;
} ty_chunk_built_t;

/*
 * A chunk's values as arrays, valid until ty_chunk_close. A null row's
 * value means nothing, but can be read: zero bytes, the address of an
 * empty varlena, or a code below dict_n.
 */
typedef struct ty_chunk_vec_t {
  uint32_t n;            /* rows */
  const void *values;    /* flat: one a row; a dictionary: dict_n.
                            A fixed type: its len bytes each, aligned
                            to 8. A varlena type: const char* each, at
                            a varlena, or at an external pointer; one
                            with a 4-byte header is aligned to 4 */
  const uint16_t *codes; /* a dictionary: row i is values[codes[i]];
                            nullptr: flat */
  uint32_t dict_n;       /* a dictionary: the values; 0: flat */
  const uint8_t *flags;  /* a byte a row, 0 or TY_VEC_NULL (ty_vec.h);
                            nullptr: no row is null */
} ty_chunk_vec_t;

/* Bounds that every matching row meets: a conjunction. Values are keys. */
typedef struct {
  bool is_null = false;  /* IS NULL */
  bool not_null = false; /* any other test */
  bool has_lo = false;
  bool lo_incl = true;
  std::string lo;
  bool has_hi = false;
  bool hi_incl = true;
  std::string hi;
  bool has_in = false; /* IN, or = */
  std::vector<std::string> in;
} ty_chunk_bound_t;

/* A chunk, read and decoded. */
typedef struct ty_chunk_t ty_chunk_t;

/*
 * The hash of key bytes that a chunk's bloom filter and sketch take. It is
 * part of the format: it never changes.
 */
uint64_t ty_chunk_key_hash(std::string_view key);

/*
 * Build a chunk of values, in row order: encode them, choose the
 * encoding, compress, and make the statistics, the filter and the sketch. More
 * than TY_CHUNK_ITEM_MAX values is TY_ERR_INVALID. A chunk with an external
 * pointer has plain encoding, a bloom filter, and sorted false; its min and max
 * may be a cut key. A pointer of another tag is TY_ERR_INVALID, and so is a
 * value of a varlena type that is not one whole varlena.
 */
int ty_chunk_build(const ty_chunk_desc_t &desc,
                   std::span<const ty_chunk_value_t> values,
                   ty_chunk_built_t &out);

/*
 * Check and decode a chunk of values of type, into arrays. A bad chunk,
 * its CRC32C included, is TY_ERR_CORRUPT.
 */
int ty_chunk_open(std::string_view file, const ty_chunk_type_t &type,
                  ty_chunk_t *&out);

/* Free a chunk from ty_chunk_open; nullptr is a no-op. */
void ty_chunk_close(ty_chunk_t *chunk);

/* The number of rows of a chunk. */
uint32_t ty_chunk_rows(const ty_chunk_t *chunk);

/* A chunk's arrays. */
void ty_chunk_vec(const ty_chunk_t *chunk, ty_chunk_vec_t &out);

/*
 * Row i of a chunk: 0 with datum viewing the value, or its external
 * pointer, valid until ty_chunk_close; 1 if it is null.
 */
int ty_chunk_get(const ty_chunk_t *chunk, uint32_t i, std::string_view &datum);

/* Append the statistics' bytes to out. */
int ty_chunk_stats_encode(const ty_chunk_stats_t &st, std::string &out);

/*
 * Read ty_chunk_stats_encode's bytes from the front of in, advancing
 * past them.
 */
int ty_chunk_stats_decode(std::string_view &in, ty_chunk_stats_t &st);

/*
 * Whether a chunk with these statistics and this filter may hold a row
 * that meets b: false means no row can. desc is what it was built with,
 * or what the keys are now: if their version differs, only the tests of
 * nulls count.
 */
bool ty_chunk_may_match(const ty_chunk_desc_t &desc, const ty_chunk_stats_t &st,
                        std::string_view filter, const ty_chunk_bound_t &b);

#endif /* TY_CHUNK_H */
