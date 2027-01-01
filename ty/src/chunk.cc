/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * chunk.cc -- ty's chunk (include/ty_chunk.h): the values of one type as
 * one immutable run of bytes, with its encodings, its statistics, its
 * filter and the pruning test.
 *
 * A chunk, in order:
 *
 *   body     zstd of the encoded values (below)
 *   stats    ty_chunk_stats_encode's bytes
 *   filter   none: an older build put a copy of the filter here. A
 *            reader passes over it
 *   tail     fixed: magic, format, encoding, rows, the sizes of
 *            the parts above, the CRC32C of all before it, magic
 *
 * The magic is "TYC1" in a release build and "TYCD" in a debug build,
 * whose host has lower limits (../../BUILDING.md): one build refuses
 * the other's chunk.
 *
 * The body, before zstd: the encoding byte, the row count, a byte
 * that says whether flag bytes follow, a flag byte a row if a row is
 * null, then the values as the encoding lays them out. Every value is
 * in the body, or its external pointer. A chunk with an external
 * pointer has plain encoding, a bloom filter of the keys' hashes, and
 * sorted false.
 */

#include "ty_chunk.h"

#include "crc.h"
#include "error.h"
#include "ty_hll.h"
#include "ty_vec.h"

#include <zstd.h>

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <new>
#include <unordered_set>

namespace {

/* The encodings. */
enum : uint8_t {
  enc_plain = 1, /* each value, in row order */
  enc_dict = 2,  /* a sorted dictionary, and bit-packed codes */
  enc_delta = 3, /* sorted integers: a base, and bit-packed deltas */
};

/* The filter's kinds. */
enum : uint8_t {
  filter_none = 0,  /* no value to filter */
  filter_exact = 1, /* the distinct keys, sorted */
  filter_bloom = 2, /* a bloom filter of the distinct keys */
};

/* A filter is an exact set while its keys total this or less. */
constexpr size_t exact_max = 4096;
/*
 * A bloom filter's bits for each distinct key, and its probes: 0.03% false
 * positives, so a list of 100 values passes 3% of the chunks that hold none
 * (ISSUE.md 2.50). More probes than 6 give fewer, but each costs time. A
 * filter says its own, so these can change.
 */
constexpr uint32_t bloom_bits_per_key = 20;
constexpr uint8_t bloom_probes = 6;

/* The tail's magic, this build's and the other's; format; size. */
#ifdef NDEBUG
constexpr uint32_t chunk_magic = 0x54594331;       /* "TYC1" */
constexpr uint32_t chunk_other_magic = 0x54594344; /* "TYCD" */
#else
constexpr uint32_t chunk_magic = 0x54594344;       /* "TYCD" */
constexpr uint32_t chunk_other_magic = 0x54594331; /* "TYC1" */
#endif
constexpr uint32_t chunk_format = 2;
/* magic, format, encoding, flags, rows, 4 sizes, CRC32C, magic. */
constexpr size_t tail_size = 4 + 4 + 1 + 1 + 4 + 4 * 4 + 4 + 4;

/*
 * A null row's flag byte in the body; 0 is a row not null. It is ty's
 * bit, so that a flag byte is read as it is, and part of the format.
 */
constexpr uint8_t flag_null = 2;
static_assert(flag_null == TY_VEC_NULL);

/* The spare bytes past a body: unpack's last load stays inside them. */
constexpr size_t body_spare = 8;

/* The stats' flag bits. */
enum : uint8_t {
  st_min_cut = 0x01,
  st_max_cut = 0x02,
  st_nan = 0x04,
  st_pos_inf = 0x08,
  st_neg_inf = 0x10,
  st_special_rows = 0x20, /* the counts of the special rows follow */
  st_sorted = 0x40,
};

/* Fail with TY_ERR_CORRUPT: what is wrong with a chunk's bytes. */
int corrupt(const char *what) {
  return ty_internal::set_error(TY_ERR_CORRUPT,
                                (std::string("chunk: ") + what).c_str());
}

/* Fail as an exception that reached an entry says: no memory, or a bug. */
int thrown(bool no_memory) {
  return no_memory
             ? ty_internal::set_error(TY_ERR_NOMEM, "out of memory")
             : ty_internal::set_error(TY_ERR_EXCEPTION, "chunk: an exception");
}

/* v in big-endian byte order: swapped on a little-endian host. */
template <typename T> T to_be(T v) {
  if constexpr (std::endian::native == std::endian::little) {
    if constexpr (8 == sizeof(T)) {
      return __builtin_bswap64(v);
    } else {
      return __builtin_bswap32(v);
    }
  }
  return v;
}

/* Append v to out as big-endian bytes. */
template <typename T> void put_be(std::string &out, T v) {
  const T be = to_be(v);
  out.append(reinterpret_cast<const char *>(&be), sizeof(be));
}

/* Append v to out as 4 big-endian bytes. */
void put_be32(std::string &out, uint32_t v) { put_be(out, v); }

/* Append v to out as 8 big-endian bytes. */
void put_be64(std::string &out, uint64_t v) { put_be(out, v); }

/* Decode 4 big-endian bytes at p, which need not be aligned. */
uint32_t get_be32(const char *p) {
  uint32_t be;
  memcpy(&be, p, sizeof(be));
  return to_be(be);
}

/* Decode 8 big-endian bytes at p, which need not be aligned. */
uint64_t get_be64(const char *p) {
  uint64_t be;
  memcpy(&be, p, sizeof(be));
  return to_be(be);
}

/* Read the little-endian integer at p, which need not be aligned. */
template <typename T> T load_le(const char *p) {
  T v;
  memcpy(&v, p, sizeof(v));
  if constexpr (std::endian::native == std::endian::big) {
    if constexpr (8 == sizeof(T)) {
      v = __builtin_bswap64(v);
    } else {
      v = __builtin_bswap32(v);
    }
  }
  return v;
}

/* Append a 32-bit length, then the bytes of s. */
void put_str(std::string &out, std::string_view s) {
  put_be32(out, static_cast<uint32_t>(s.size()));
  out.append(s.data(), s.size());
}

/*
 * Append a value of a type of len bytes, or of a varlena type if len is
 * negative: a varlena as put_str does; a fixed value as its len bytes, and
 * a null row's (empty) as len zeros.
 */
void put_value(std::string &out, std::string_view d, int len) {
  if (len < 0) {
    put_str(out, d);
  } else if (d.empty()) {
    out.append(static_cast<size_t>(len), '\0');
  } else {
    out.append(d.data(), d.size());
  }
}

/* View put_str's bytes at the front of in; false if cut short. */
bool get_view(std::string_view &in, std::string_view &s) {
  if (in.size() < 4) {
    return false;
  }
  uint32_t n = get_be32(in.data());
  if (in.size() - 4 < n) {
    return false;
  }
  s = in.substr(4, n);
  in.remove_prefix(4 + n);
  return true;
}

/* Read put_str's bytes from the front of in; false if cut short. */
bool get_str(std::string_view &in, std::string &s) {
  std::string_view v;
  if (!get_view(in, v)) {
    return false;
  }
  s = v;
  return true;
}

/* Read a big-endian integer of 4 bytes from the front of in. */
bool get_u32(std::string_view &in, uint32_t &v) {
  if (in.size() < 4) {
    return false;
  }
  v = get_be32(in.data());
  in.remove_prefix(4);
  return true;
}

/* The bits a value up to max needs: 0 for max 0. */
uint8_t bits_for(uint64_t max) {
  return max == 0 ? 0 : static_cast<uint8_t>(64 - std::countl_zero(max));
}

/* Append n values of width bits each, packed low bit first. */
void pack(std::string &out, const std::vector<uint64_t> &v, uint8_t bits) {
  size_t start = out.size();
  out.append((v.size() * bits + 7) / 8, '\0');
  unsigned char *p = reinterpret_cast<unsigned char *>(out.data() + start);
  size_t bit = 0;
  for (uint64_t x : v) {
    for (uint8_t b = 0; b < bits; b++, bit++) {
      if ((x >> b) & 1) {
        p[bit / 8] |= static_cast<unsigned char>(1u << (bit % 8));
      }
    }
  }
}

/*
 * Read n values of bits bits each from the front of in, low bit first,
 * into out, whose type is as wide: false if they are cut short. Past
 * in's end are body_spare bytes.
 * 1. A value of up to 56 bits is in the 8 bytes from its first bit's.
 * 2. A wider one is read a bit at a time.
 */
template <typename T>
bool unpack(std::string_view &in, size_t n, uint8_t bits, T *out) {
  static_assert(8 <= body_spare);
  if (bits > 8 * sizeof(T)) {
    return false;
  }
  const size_t bytes = (n * bits + 7) / 8;
  if (in.size() < bytes) {
    return false;
  }
  const char *p = in.data();
  in.remove_prefix(bytes);
  // 1. One load a value.
  if (bits <= 56) {
    const uint64_t mask = (uint64_t(1) << bits) - 1;
    size_t bit = 0;
    for (size_t i = 0; i < n; i++, bit += bits) {
      uint64_t x = load_le<uint64_t>(p + bit / 8);
      out[i] = static_cast<T>((x >> (bit % 8)) & mask);
    }
    return true;
  }
  // 2. A bit at a time.
  size_t bit = 0;
  for (size_t i = 0; i < n; i++) {
    uint64_t x = 0;
    for (uint8_t b = 0; b < bits; b++, bit++) {
      if ((static_cast<unsigned char>(p[bit / 8]) >> (bit % 8)) & 1) {
        x |= uint64_t(1) << b;
      }
    }
    out[i] = static_cast<T>(x);
  }
  return true;
}

/*
 * Read n flag bytes from the front of in into out: false if they are cut
 * short, or one is not a flag byte.
 */
bool get_flags(std::string_view &in, size_t n, std::vector<uint8_t> &out) {
  if (in.size() < n) {
    return false;
  }
  out.resize(n);
  uint8_t bad = 0;
  for (size_t i = 0; i < n; i++) {
    out[i] = static_cast<uint8_t>(in[i]);
    bad |= out[i] & static_cast<uint8_t>(~flag_null);
  }
  in.remove_prefix(n);
  return 0 == bad;
}

/*
 * A 64-bit hash of key bytes, for the bloom filter: FNV-1a, then the
 * finalizer of splitmix64 to spread its bits. It is part of the file
 * format: it must never change.
 */
uint64_t key_hash(std::string_view k) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (unsigned char c : k) {
    h = (h ^ c) * 0x100000001b3ull;
  }
  h ^= h >> 30;
  h *= 0xbf58476d1ce4e5b9ull;
  h ^= h >> 27;
  h *= 0x94d049bb133111ebull;
  h ^= h >> 31;
  return h;
}

/* The bit of probe i of hash h in a filter of nbits bits. */
uint32_t probe_bit(uint64_t h, uint8_t i, uint32_t nbits) {
  uint64_t h1 = h, h2 = (h >> 32) | (h << 32);
  return static_cast<uint32_t>((h1 + i * h2) % nbits);
}

/* An integer datum of width bytes, little-endian, as int64. */
int64_t int_of(std::string_view d) {
  if (d.size() == 2) {
    int16_t v;
    memcpy(&v, d.data(), 2);
    return v;
  }
  if (d.size() == 4) {
    int32_t v;
    memcpy(&v, d.data(), 4);
    return v;
  }
  int64_t v;
  memcpy(&v, d.data(), 8);
  return v;
}

/* Whether some value of st may be above k (or at it, with incl). */
bool may_be_above(const ty_chunk_stats_t &st, const ty_chunk_desc_t &sp,
                  std::string_view k, bool incl) {
  // The greatest value present: NaN, +infinity, then the max.
  std::string_view top;
  bool cut = false;
  if (st.has_nan && !sp.nan.empty()) {
    top = sp.nan;
  } else if (st.has_pos_inf && !sp.pos_inf.empty()) {
    top = sp.pos_inf;
  } else if (!st.max.empty()) {
    top = st.max;
    cut = st.max_cut;
  } else if (st.has_neg_inf && !sp.neg_inf.empty()) {
    top = sp.neg_inf;
  } else {
    return false;
  }
  if (cut) {
    return k.substr(0, top.size()).compare(top) <= 0;
  }
  int c = top.compare(k);
  return incl ? c >= 0 : c > 0;
}

/* Whether some value of st may be below k (or at it, with incl). */
bool may_be_below(const ty_chunk_stats_t &st, const ty_chunk_desc_t &sp,
                  std::string_view k, bool incl) {
  // The least value present: -infinity, then the min, then the
  // values above every finite one.
  std::string_view low;
  if (st.has_neg_inf && !sp.neg_inf.empty()) {
    low = sp.neg_inf;
  } else if (!st.min.empty()) {
    low = st.min; // a cut min is still a lower bound
  } else if (st.has_pos_inf && !sp.pos_inf.empty()) {
    low = sp.pos_inf;
  } else if (st.has_nan && !sp.nan.empty()) {
    low = sp.nan;
  } else {
    return false;
  }
  int c = low.compare(k);
  return incl ? c <= 0 : c < 0;
}

/* Whether the filter may hold key k. */
bool filter_may_hold(std::string_view filter, std::string_view k) {
  if (filter.empty()) {
    return true;
  }
  std::string_view in = filter;
  uint8_t kind = static_cast<uint8_t>(in[0]);
  in.remove_prefix(1);
  if (kind == filter_none) {
    return false;
  }
  if (kind == filter_exact) {
    uint32_t n;
    if (!get_u32(in, n)) {
      return true;
    }
    for (uint32_t i = 0; i < n; i++) {
      std::string_view e;
      if (!get_view(in, e)) {
        return true;
      }
      int c = e.compare(k);
      if (c == 0) {
        return true;
      }
      // Sorted: past k, k is not there.
      if (c > 0) {
        return false;
      }
    }
    return false;
  }
  if (kind == filter_bloom) {
    if (in.size() < 5) {
      return true;
    }
    uint8_t probes = static_cast<uint8_t>(in[0]);
    uint32_t nbits = get_be32(in.data() + 1);
    in.remove_prefix(5);
    // In 64 bits: nbits is the filter's word, and near 2^32 the sum wraps.
    if (nbits == 0 || in.size() < (size_t(nbits) + 7) / 8) {
      return true;
    }
    uint64_t h = key_hash(k);
    for (uint8_t i = 0; i < probes; i++) {
      uint32_t b = probe_bit(h, i, nbits);
      if (!((in[b / 8] >> (b % 8)) & 1)) {
        return false;
      }
    }
    return true;
  }
  return true;
}

/*
 * View the keys of filter, an exact set, in keys, in their order. Returns
 * false if it is of another kind, or cut short.
 */
bool exact_keys(std::string_view filter, std::vector<std::string_view> &keys) {
  if (filter.empty() || filter_exact != static_cast<uint8_t>(filter[0])) {
    return false;
  }
  filter.remove_prefix(1);
  uint32_t n;
  // A key takes 4 bytes or more, its length: no count asks for more memory
  // than the filter may fill.
  if (!get_u32(filter, n) || n > filter.size() / 4) {
    return false;
  }
  keys.resize(n);
  for (std::string_view &k : keys) {
    if (!get_view(filter, k)) {
      return false;
    }
  }
  return true;
}

} // namespace

/*
 * A chunk decoded into arrays (ty_chunk_vec_t). The values are a fixed
 * type's bytes in fixed, or a varlena type's addresses in ptrs; those
 * point into body, or at no_varlena for a null row.
 */
struct ty_chunk_t {
  ty_chunk_type_t type = {0, false};
  uint32_t n = 0;                /* rows */
  uint32_t nvalues = 0;          /* values: n, or the dictionary's */
  bool dict = false;             /* codes are the rows */
  std::unique_ptr<char[]> fixed; /* nvalues of type.len bytes */
  std::vector<const char *> ptrs;
  std::vector<uint16_t> codes;
  std::vector<uint8_t> flags; /* empty: no row is null */
  std::string body;           /* empty for a fixed type */
};

namespace {

/* What a null row of a varlena type points at: an empty varlena. */
constexpr char no_varlena[1] = {'\x03'};

/* Whether v is a TOAST pointer: its first byte is the mark. */
bool is_pointer(std::string_view v) {
  return !v.empty() && v[0] == TY_CHUNK_PTR_MARK;
}

/* Whether v is an external pointer: its mark, its tag and its length. */
bool is_ext_ptr(std::string_view v) {
  return v.size() == TY_CHUNK_EXT_LEN && is_pointer(v) &&
         static_cast<uint8_t>(v[1]) == TY_CHUNK_EXT_TAG;
}

/* The data of the whole varlena v, which is no pointer, after its header. */
std::string_view payload(std::string_view v) {
  if (v.empty()) {
    return {};
  }
  if (static_cast<uint8_t>(v[0]) & 0x01) {
    return v.substr(1);
  }
  if (v.size() < 4 || (load_le<uint32_t>(v.data()) & 0x03) != 0) {
    return {};
  }
  return v.substr(4);
}

/*
 * Whether v is one whole varlena by its header, neither compressed nor a
 * TOAST pointer, whose header says a length of 0.
 */
bool is_varlena(std::string_view v) {
  if (v.empty()) {
    return false;
  }
  const uint8_t first = static_cast<uint8_t>(v[0]);
  if (first & 1) {
    return v.size() == first >> 1;
  }
  if (v.size() < 4) {
    return false;
  }
  const uint32_t header = load_le<uint32_t>(v.data());
  return 0 == (header & 3) && v.size() == header >> 2;
}

/*
 * The whole varlena at p, which is_varlena said yes to, or the
 * external pointer, which is_ext_ptr did.
 */
std::string_view varlena_at(const char *p) {
  if (*p == TY_CHUNK_PTR_MARK) {
    return {p, TY_CHUNK_EXT_LEN};
  }
  const uint8_t first = static_cast<uint8_t>(*p);
  const size_t len = first & 1 ? first >> 1 : load_le<uint32_t>(p) >> 2;
  return {p, len};
}

/*
 * Read n values of len bytes each, put_value's, from the front of in into
 * out: a row flags has as null, if it is not nullptr, must be zeros.
 * Returns false if they are cut short, a null row is not zeros, or len is
 * no fixed type's.
 */
bool get_fixed(std::string_view &in, size_t n, const uint8_t *flags, size_t len,
               char *out) {
  const bool known = 1 == len || 2 == len || 4 == len || 8 == len ||
                     16 == len || 64 == len; // 64: name
  if (!known || in.size() / len < n) {
    return false;
  }
  memcpy(out, in.data(), n * len);
  in.remove_prefix(n * len);
  // Nulls are rare: the test runs only on a chunk that has one.
  uint8_t bad = 0;
  for (size_t i = 0; flags && i < n; i++) {
    for (size_t j = 0; flags[i] && j < len; j++) {
      bad |= static_cast<uint8_t>(out[i * len + j]);
    }
  }
  return 0 == bad;
}

/*
 * Read n varlenas, put_str's, from the front of the body's in, and their
 * addresses into out. Returns false if one is cut short, or is no varlena.
 * 1. Its length; a null row's is 0.
 * 2. The varlena, whose header must say that length; or an external
 *    pointer, of its length and tag.
 * 3. One with a 4-byte header is aligned to 4, as PostgreSQL's macros need:
 *    it is moved left, over the length just read.
 */
bool get_varlenas(std::string_view &in, size_t n, const uint8_t *flags,
                  std::vector<const char *> &out) {
  // The bytes are the body's own, which the caller may write.
  char *p = const_cast<char *>(in.data());
  const char *end = p + in.size();
  out.resize(n);
  for (size_t i = 0; i < n; i++) {
    // 1. Its length.
    if (end - p < 4) {
      return false;
    }
    const size_t len = get_be32(p);
    p += 4;
    if (static_cast<size_t>(end - p) < len) {
      return false;
    }
    if (flags && flags[i]) {
      if (0 != len) {
        return false;
      }
      out[i] = no_varlena;
      continue;
    }
    // 2. The varlena, or an external pointer.
    if (!is_varlena({p, len}) && !is_ext_ptr({p, len})) {
      return false;
    }
    // 3. Its alignment.
    char *at = p;
    const size_t off = reinterpret_cast<uintptr_t>(p) % 4;
    if (0 == (*p & 1) && 0 != off) {
      at -= off;
      memmove(at, p, len);
    }
    out[i] = at;
    p += len;
  }
  in.remove_prefix(p - in.data());
  return true;
}

/*
 * The n values at the front of in, of chunk's type, into chunk. Returns false
 * if one is cut short or bad.
 */
bool get_values(std::string_view &in, size_t n, const uint8_t *flags,
                ty_chunk_t *chunk) {
  // A varlena has a length of 4 bytes, and a fixed value its len bytes: no
  // count asks for more memory than its body may fill.
  const size_t len = chunk->type.len < 0 ? 4 : chunk->type.len;
  if (0 == len || n > in.size() / len) {
    return false;
  }
  chunk->nvalues = static_cast<uint32_t>(n);
  if (chunk->type.len < 0) {
    return get_varlenas(in, n, flags, chunk->ptrs);
  }
  chunk->fixed.reset(new char[n * len]);
  return get_fixed(in, n, flags, len, chunk->fixed.get());
}

/*
 * The integers of type T that a delta body holds: the first, then each next
 * one's difference from the one before. The sums wrap, as the writer's do.
 */
template <typename T>
bool get_deltas(std::string_view &in, size_t n, uint64_t base, uint8_t bits,
                char *out) {
  std::vector<uint64_t> deltas(n ? n - 1 : 0);
  if (!unpack(in, deltas.size(), bits, deltas.data())) {
    return false;
  }
  for (size_t i = 0; i < n; i++) {
    base += i > 0 ? deltas[i - 1] : 0;
    const T v = static_cast<T>(base);
    memcpy(out + i * sizeof(T), &v, sizeof(T));
  }
  return true;
}

} // namespace

/* Append st's bytes; see ty_chunk.h. */
int ty_chunk_stats_encode(const ty_chunk_stats_t &st, std::string &out) try {
  put_be32(out, st.rows);
  put_be32(out, st.nulls);
  put_be32(out, st.distinct);
  uint8_t f = (st.min_cut ? st_min_cut : 0) | (st.max_cut ? st_max_cut : 0) |
              (st.has_nan ? st_nan : 0) | (st.has_pos_inf ? st_pos_inf : 0) |
              (st.has_neg_inf ? st_neg_inf : 0) | (st.sorted ? st_sorted : 0);
  // A chunk with no NaN and no infinity has no counts to write.
  const bool counts = st.nan_rows || st.pos_inf_rows || st.neg_inf_rows;
  out.push_back(static_cast<char>(f | (counts ? st_special_rows : 0)));
  put_str(out, st.min);
  put_str(out, st.max);
  put_str(out, st.key_version);
  if (counts) {
    put_be32(out, st.nan_rows);
    put_be32(out, st.pos_inf_rows);
    put_be32(out, st.neg_inf_rows);
  }
  return 0;
} catch (const std::bad_alloc &) {
  return thrown(true);
} catch (...) {
  return thrown(false);
}

/* Read ty_chunk_stats_encode's bytes; see ty_chunk.h. */
int ty_chunk_stats_decode(std::string_view &in, ty_chunk_stats_t &st) try {
  if (!get_u32(in, st.rows) || !get_u32(in, st.nulls) ||
      !get_u32(in, st.distinct) || in.empty()) {
    return corrupt("statistics cut short");
  }
  uint8_t f = static_cast<uint8_t>(in[0]);
  in.remove_prefix(1);
  st.min_cut = f & st_min_cut;
  st.max_cut = f & st_max_cut;
  st.has_nan = f & st_nan;
  st.has_pos_inf = f & st_pos_inf;
  st.has_neg_inf = f & st_neg_inf;
  st.sorted = f & st_sorted;
  if (!get_str(in, st.min) || !get_str(in, st.max) ||
      !get_str(in, st.key_version)) {
    return corrupt("statistics cut short");
  }
  st.nan_rows = st.pos_inf_rows = st.neg_inf_rows = 0;
  if ((f & st_special_rows) &&
      (!get_u32(in, st.nan_rows) || !get_u32(in, st.pos_inf_rows) ||
       !get_u32(in, st.neg_inf_rows))) {
    return corrupt("statistics cut short");
  }
  return 0;
} catch (const std::bad_alloc &) {
  return thrown(true);
} catch (...) {
  return thrown(false);
}

/* The hash a chunk's bloom filter takes; see ty_chunk.h. */
uint64_t ty_chunk_key_hash(std::string_view key) { return key_hash(key); }

/* Build a chunk; see ty_chunk.h. */
int ty_chunk_build(const ty_chunk_desc_t &desc,
                   std::span<const ty_chunk_value_t> values,
                   ty_chunk_built_t &out) try {
  out = ty_chunk_built_t();
  ty_chunk_stats_t &st = out.stats;
  const size_t n = values.size();
  if (n > TY_CHUNK_ITEM_MAX) {
    return ty_internal::set_error(TY_ERR_INVALID, "chunk: too many values");
  }
  const bool varlena = desc.type.len < 0;
  st.rows = static_cast<uint32_t>(n);
  st.key_version = std::string(desc.key_version);
  // A chunk with an external pointer counts and filters by hashes: its
  // external keys are cut.
  bool external = false;
  for (size_t i = 0; varlena && i < n; i++) {
    external = external || (!values[i].isnull && is_pointer(values[i].datum));
  }
  // 1. Each value's key, for the statistics, the filter and order.
  std::vector<std::string> keys(n);
  std::vector<uint8_t> nulls(n, 0);
  std::unordered_set<std::string> distinct;
  std::unordered_set<uint64_t> hashes;
  std::string last;
  bool any = false, finite = false;
  bool min_of_cut = false, max_of_cut = false;
  st.sorted = !external;
  for (size_t i = 0; i < n; i++) {
    if (values[i].isnull) {
      nulls[i] = 1;
      st.nulls++;
      continue;
    }
    std::string_view d = values[i].datum;
    // An external pointer's key and hash are the caller's; any other
    // TOAST pointer has no place in a chunk.
    const bool cut = varlena && is_pointer(d);
    if (cut) {
      if (!is_ext_ptr(d) || values[i].key.empty() ||
          values[i].key.size() > TY_CHUNK_MINMAX_MAX) {
        return ty_internal::set_error(TY_ERR_INVALID,
                                      "chunk: a TOAST pointer, or an external "
                                      "pointer without its key");
      }
      keys[i] = std::string(values[i].key);
      hashes.insert(values[i].hash);
    } else if (varlena && !is_varlena(d)) {
      // Refused here: the chunk would build, and then not open.
      return ty_internal::set_error(TY_ERR_INVALID,
                                    "chunk: a value that is not a varlena");
    } else {
      // The key is of the value: a varlena's data, past its header.
      if (desc.key(desc.ctx, varlena ? payload(d) : d, keys[i]) != 0) {
        return -1;
      }
      if (external) {
        hashes.insert(key_hash(keys[i]));
      } else {
        distinct.insert(keys[i]);
      }
    }
    const std::string &k = keys[i];
    if (any && k < last) {
      st.sorted = false;
    }
    last = k;
    any = true;
    // NaN and the infinities go to the flags; the rest to min, max.
    if (!desc.nan.empty() && k == desc.nan) {
      st.has_nan = true;
      st.nan_rows++;
    } else if (!desc.pos_inf.empty() && k == desc.pos_inf) {
      st.has_pos_inf = true;
      st.pos_inf_rows++;
    } else if (!desc.neg_inf.empty() && k == desc.neg_inf) {
      st.has_neg_inf = true;
      st.neg_inf_rows++;
    } else {
      // A cut key that ties a min or a max makes it cut: the whole
      // key may be past it.
      if (!finite) {
        st.min = st.max = k;
        min_of_cut = max_of_cut = cut;
        finite = true;
      } else {
        if (k < st.min) {
          st.min = k;
          min_of_cut = cut;
        } else if (k == st.min) {
          min_of_cut = min_of_cut || cut;
        }
        if (k > st.max) {
          st.max = k;
          max_of_cut = cut;
        } else if (k == st.max) {
          max_of_cut = max_of_cut || cut;
        }
      }
    }
  }
  st.distinct =
      static_cast<uint32_t>(external ? hashes.size() : distinct.size());
  // Cut min and max: a prefix of the min is still a lower bound.
  st.min_cut = min_of_cut;
  st.max_cut = max_of_cut;
  if (st.min.size() > TY_CHUNK_MINMAX_MAX) {
    st.min.resize(TY_CHUNK_MINMAX_MAX);
    st.min_cut = true;
  }
  if (st.max.size() > TY_CHUNK_MINMAX_MAX) {
    st.max.resize(TY_CHUNK_MINMAX_MAX);
    st.max_cut = true;
  }
  // 2. The filter: the exact set, or a bloom filter; of the hashes
  // alone with an external pointer.
  auto bloom = [&](const std::vector<uint64_t> &hs) {
    uint32_t nbits = static_cast<uint32_t>(hs.size()) * bloom_bits_per_key;
    std::string bits((nbits + 7) / 8, '\0');
    for (uint64_t h : hs) {
      for (uint8_t p = 0; p < bloom_probes; p++) {
        uint32_t b = probe_bit(h, p, nbits);
        bits[b / 8] = static_cast<char>(bits[b / 8] | (1 << (b % 8)));
      }
    }
    out.filter.push_back(static_cast<char>(filter_bloom));
    out.filter.push_back(static_cast<char>(bloom_probes));
    put_be32(out.filter, nbits);
    out.filter.append(bits);
  };
  // The sketch takes the hash of each distinct key, here too.
  uint8_t reg[size_t{1} << TY_CHUNK_SKETCH_WIDTH] = {};
  ty_hll_t hll = {TY_CHUNK_SKETCH_WIDTH, sizeof reg, 0, reg};
  auto sketch = [&](uint64_t h) {
    ty_hll_add(&hll, static_cast<uint32_t>(h >> 32));
  };
  if (external) {
    std::vector<uint64_t> hs(hashes.begin(), hashes.end());
    std::sort(hs.begin(), hs.end());
    std::for_each(hs.begin(), hs.end(), sketch);
    bloom(hs);
  } else {
    std::vector<std::string> fk(distinct.begin(), distinct.end());
    std::sort(fk.begin(), fk.end());
    size_t total = 0;
    for (const std::string &k : fk) {
      total += k.size();
    }
    if (fk.empty()) {
      out.filter.push_back(static_cast<char>(filter_none));
    } else if (total <= exact_max) {
      out.filter.push_back(static_cast<char>(filter_exact));
      put_be32(out.filter, static_cast<uint32_t>(fk.size()));
      for (const std::string &k : fk) {
        put_str(out.filter, k);
        sketch(key_hash(k));
      }
    } else {
      std::vector<uint64_t> hs;
      for (const std::string &k : fk) {
        hs.push_back(key_hash(k));
      }
      std::for_each(hs.begin(), hs.end(), sketch);
      bloom(hs);
    }
  }
  out.sketch.resize(TY_HLL_PACK_MAX(TY_CHUNK_SKETCH_WIDTH));
  out.sketch.resize(
      ty_hll_pack(&hll, reinterpret_cast<uint8_t *>(out.sketch.data())));
  // 3. Each row's datum: its value, or its external pointer.
  std::vector<std::string> datums(n);
  for (size_t i = 0; i < n; i++) {
    if (nulls[i]) {
      continue;
    }
    // A fixed value is its type's bytes: the body keeps no length.
    if (!varlena && values[i].datum.size() != size_t(desc.type.len)) {
      return ty_internal::set_error(TY_ERR_INVALID,
                                    "chunk: a value of another length");
    }
    datums[i] = std::string(values[i].datum);
  }
  // 4. The encoding: delta for sorted integers with no null, else
  // a dictionary where it is smaller than plain, else plain; plain
  // with an external pointer, as each pointer is distinct.
  uint8_t enc = enc_plain;
  std::vector<std::string> dict;
  if (desc.type.integer && st.nulls == 0 && st.sorted && n > 0) {
    enc = enc_delta;
  } else if (n > 0 && !external) {
    // The dictionary holds datums, in key order; datums of equal keys
    // are distinct datums still.
    std::vector<std::pair<std::string, std::string>> kd;
    {
      std::unordered_set<std::string> seen;
      for (size_t i = 0; i < n; i++) {
        if (!nulls[i] && seen.insert(datums[i]).second) {
          kd.emplace_back(keys[i], datums[i]);
        }
      }
    }
    std::sort(kd.begin(), kd.end());
    // As put_value lays them out: a varlena with its length, a fixed
    // value as its bytes, and a null row's fixed value as zeros.
    size_t plain = 0, dsize = 4 + (varlena ? 4 * kd.size() : 0);
    for (size_t i = 0; i < n; i++) {
      plain += varlena ? datums[i].size() + 4 : desc.type.len;
    }
    for (const auto &[k, d] : kd) {
      dsize += d.size();
    }
    dsize += (n * bits_for(kd.empty() ? 0 : kd.size() - 1) + 7) / 8 + 1;
    if (!kd.empty() && dsize < plain) {
      enc = enc_dict;
      for (auto &[k, d] : kd) {
        dict.push_back(std::move(d));
      }
    }
  }
  // 5. The body.
  std::string body;
  body.push_back(static_cast<char>(enc));
  put_be32(body, static_cast<uint32_t>(n));
  uint8_t has_flags = st.nulls ? 1 : 0;
  body.push_back(static_cast<char>(has_flags));
  for (size_t i = 0; st.nulls && i < n; i++) {
    body.push_back(nulls[i] ? static_cast<char>(flag_null) : '\0');
  }
  if (enc == enc_delta) {
    int64_t base = int_of(datums[0]);
    std::vector<uint64_t> deltas;
    uint64_t maxd = 0;
    for (size_t i = 1; i < n; i++) {
      // Unsigned: the difference of two int64 may pass int64.
      uint64_t dl = static_cast<uint64_t>(int_of(datums[i])) -
                    static_cast<uint64_t>(int_of(datums[i - 1]));
      deltas.push_back(dl);
      maxd = std::max(maxd, dl);
    }
    put_be64(body, static_cast<uint64_t>(base));
    body.push_back(static_cast<char>(datums[0].size()));
    uint8_t bits = bits_for(maxd);
    body.push_back(static_cast<char>(bits));
    pack(body, deltas, bits);
  } else if (enc == enc_dict) {
    put_be32(body, static_cast<uint32_t>(dict.size()));
    for (const std::string &d : dict) {
      put_value(body, d, desc.type.len);
    }
    std::vector<uint64_t> codes(n, 0);
    // Each row's code: its datum's place in the dictionary.
    std::vector<std::pair<std::string_view, uint32_t>> at;
    for (uint32_t c = 0; c < dict.size(); c++) {
      at.emplace_back(dict[c], c);
    }
    std::sort(at.begin(), at.end());
    for (size_t i = 0; i < n; i++) {
      if (nulls[i]) {
        continue;
      }
      auto it = std::lower_bound(
          at.begin(), at.end(), std::string_view(datums[i]),
          [](const auto &a, std::string_view b) { return a.first < b; });
      codes[i] = it->second;
    }
    uint8_t bits = bits_for(dict.size() - 1);
    body.push_back(static_cast<char>(bits));
    pack(body, codes, bits);
  } else {
    for (size_t i = 0; i < n; i++) {
      put_value(body, datums[i], desc.type.len);
    }
  }
  // 6. Compress the body, and lay out the file.
  std::string z(ZSTD_compressBound(body.size()), '\0');
  size_t zn = ZSTD_compress(z.data(), z.size(), body.data(), body.size(), 3);
  if (ZSTD_isError(zn)) {
    return ty_internal::set_error(
        TY_ERR_INVALID,
        (std::string("chunk: zstd: ") + ZSTD_getErrorName(zn)).c_str());
  }
  z.resize(zn);
  std::string stats;
  if (ty_chunk_stats_encode(st, stats) != 0) {
    return -1;
  }
  std::string &f = out.file;
  f.append(z);
  f.append(stats);
  put_be32(f, chunk_magic);
  put_be32(f, chunk_format);
  f.push_back(static_cast<char>(enc));
  f.push_back(0);
  put_be32(f, static_cast<uint32_t>(n));
  put_be32(f, static_cast<uint32_t>(z.size()));
  put_be32(f, static_cast<uint32_t>(body.size()));
  put_be32(f, static_cast<uint32_t>(stats.size()));
  put_be32(f, 0); // no filter: the host stores it
  put_be32(f, ty_internal::crc32c(0, f.data(), f.size()));
  put_be32(f, chunk_magic);
  return 0;
} catch (const std::bad_alloc &) {
  return thrown(true);
} catch (...) {
  return thrown(false);
}

/*
 * Check and decode a chunk; see ty_chunk.h.
 * 1. Check the tail, the CRC32C and the sizes, the body's with its zstd
 *    frame before its memory is taken, and decompress the body.
 * 2. The flag bytes, if a row is null.
 * 3. The values, by the encoding. A fixed type's are copied to an array; a
 *    varlena type's stay in the body.
 * 4. Keep the body if the values are in it.
 */
int ty_chunk_open(std::string_view file, const ty_chunk_type_t &type,
                  ty_chunk_t *&out) try {
  out = nullptr;
  // 1. The tail, and the body.
  if (file.size() < tail_size) {
    return corrupt("file shorter than its tail");
  }
  const char *t = file.data() + file.size() - tail_size;
  if (get_be32(t) != chunk_magic ||
      get_be32(t + tail_size - 4) != chunk_magic) {
    if (get_be32(t) == chunk_other_magic) {
#ifdef NDEBUG
      return corrupt("file made by a debug build");
#else
      return corrupt("file made by a release build");
#endif
    }
    return corrupt("bad magic");
  }
  if (get_be32(t + 4) != chunk_format) {
    return corrupt("unknown format");
  }
  uint32_t rows = get_be32(t + 10);
  uint32_t zlen = get_be32(t + 14);
  uint32_t rawlen = get_be32(t + 18);
  uint32_t slen = get_be32(t + 22);
  uint32_t flen = get_be32(t + 26);
  uint32_t crc = get_be32(t + 30);
  size_t covered = file.size() - 8;
  if (ty_internal::crc32c(0, file.data(), covered) != crc) {
    return corrupt("CRC32C mismatch");
  }
  if (uint64_t(zlen) + slen + flen + tail_size != file.size()) {
    return corrupt("part sizes do not add up");
  }
  if (ZSTD_getFrameContentSize(file.data(), zlen) != rawlen) {
    return corrupt("body size is not its frame's");
  }
  // The chunk is made first, and the body decompressed into the chunk's own
  // string: the varlenas' pointers go into it, and a string that is moved can
  // keep its bytes inline and leave the pointers where they were.
  std::unique_ptr<ty_chunk_t> chunk(new ty_chunk_t);
  std::string &body = chunk->body;
  body.assign(rawlen + body_spare, '\0');
  size_t got = ZSTD_decompress(body.data(), rawlen, file.data(), zlen);
  if (ZSTD_isError(got) || got != rawlen) {
    return corrupt("bad zstd body");
  }
  std::string_view in(body.data(), rawlen);
  if (in.size() < 6) {
    return corrupt("body cut short");
  }
  uint8_t enc = static_cast<uint8_t>(in[0]);
  uint32_t n = get_be32(in.data() + 1);
  uint8_t has_flags = static_cast<uint8_t>(in[5]);
  in.remove_prefix(6);
  if (n != rows) {
    return corrupt("row counts differ");
  }
  if (n > TY_CHUNK_READ_MAX) {
    return corrupt("too many rows");
  }
  chunk->type = type;
  chunk->n = n;
  // 2. The flag bytes.
  if (has_flags && !get_flags(in, n, chunk->flags)) {
    return corrupt("bad flag bytes");
  }
  const uint8_t *flags = has_flags ? chunk->flags.data() : nullptr;
  // 3. The values.
  if (enc == enc_delta) {
    if (in.size() < 10) {
      return corrupt("delta header cut short");
    }
    uint64_t base = get_be64(in.data());
    uint8_t width = static_cast<uint8_t>(in[8]);
    uint8_t bits = static_cast<uint8_t>(in[9]);
    in.remove_prefix(10);
    if (!type.integer || width != type.len || flags) {
      return corrupt("delta of a type that has none");
    }
    chunk->nvalues = n;
    chunk->fixed.reset(new char[size_t(n) * width]);
    char *p = chunk->fixed.get();
    if (!(width == 2   ? get_deltas<int16_t>(in, n, base, bits, p)
          : width == 4 ? get_deltas<int32_t>(in, n, base, bits, p)
                       : get_deltas<int64_t>(in, n, base, bits, p))) {
      return corrupt("deltas cut short");
    }
  } else if (enc == enc_dict) {
    uint32_t dn;
    if (!get_u32(in, dn)) {
      return corrupt("dictionary cut short");
    }
    if (dn > n) {
      return corrupt("dictionary larger than its chunk");
    }
    if (!get_values(in, dn, nullptr, chunk.get()) || in.empty()) {
      return corrupt("bad dictionary");
    }
    uint8_t bits = static_cast<uint8_t>(in[0]);
    in.remove_prefix(1);
    chunk->dict = true;
    chunk->codes.resize(n);
    if (!unpack(in, n, bits, chunk->codes.data())) {
      return corrupt("codes cut short");
    }
    uint32_t bad = 0;
    for (uint32_t i = 0; i < n; i++) {
      bad |= chunk->codes[i] >= dn;
    }
    if (bad) {
      return corrupt("code past the dictionary");
    }
  } else if (enc == enc_plain) {
    if (!get_values(in, n, flags, chunk.get())) {
      return corrupt("bad values");
    }
  } else {
    return corrupt("unknown encoding");
  }
  // 4. Keep the body if the values are in it: a fixed type's are copied out.
  if (type.len >= 0) {
    std::string().swap(chunk->body);
  }
  out = chunk.release();
  return 0;
} catch (const std::bad_alloc &) {
  return thrown(true);
} catch (...) {
  return thrown(false);
}

/* Free a chunk; see ty_chunk.h. */
void ty_chunk_close(ty_chunk_t *chunk) { delete chunk; }

/* The rows of a chunk; see ty_chunk.h. */
uint32_t ty_chunk_rows(const ty_chunk_t *chunk) { return chunk->n; }

/* A chunk's arrays; see ty_chunk.h. */
void ty_chunk_vec(const ty_chunk_t *chunk, ty_chunk_vec_t &out) {
  out.n = chunk->n;
  out.values = chunk->type.len < 0
                   ? static_cast<const void *>(chunk->ptrs.data())
                   : chunk->fixed.get();
  out.codes = chunk->dict ? chunk->codes.data() : nullptr;
  out.dict_n = chunk->dict ? chunk->nvalues : 0;
  out.flags = chunk->flags.empty() ? nullptr : chunk->flags.data();
}

/* Row i of a chunk; see ty_chunk.h. */
int ty_chunk_get(const ty_chunk_t *chunk, uint32_t i, std::string_view &datum) {
  datum = std::string_view();
  if (!chunk->flags.empty() && chunk->flags[i]) {
    return 1;
  }
  const uint32_t k = chunk->dict ? chunk->codes[i] : i;
  if (chunk->type.len < 0) {
    datum = varlena_at(chunk->ptrs[k]);
  } else {
    const size_t len = chunk->type.len;
    datum = {chunk->fixed.get() + k * len, len};
  }
  return 0;
}

/*
 * Whether a chunk may hold a row meeting b; see ty_chunk.h. For a list it
 * makes an array of the filter's keys: if memory runs out, it says it may.
 */
bool ty_chunk_may_match(const ty_chunk_desc_t &desc, const ty_chunk_stats_t &st,
                        std::string_view filter,
                        const ty_chunk_bound_t &b) try {
  // IS NULL needs a null; any other test a value.
  if (b.is_null && st.nulls == 0) {
    return false;
  }
  bool needs_value = b.not_null || b.has_lo || b.has_hi || b.has_in;
  if (needs_value && st.nulls == st.rows) {
    return false;
  }
  if (!b.has_lo && !b.has_hi && !b.has_in) {
    return true;
  }
  // Keys of another version of their order may sort otherwise: min,
  // max and the filter say nothing.
  if (st.key_version != desc.key_version) {
    return true;
  }
  if (b.has_lo && !may_be_above(st, desc, b.lo, b.lo_incl)) {
    return false;
  }
  if (b.has_hi && !may_be_below(st, desc, b.hi, b.hi_incl)) {
    return false;
  }
  // An equality: the filter too.
  if (b.has_lo && b.has_hi && b.lo_incl && b.hi_incl && b.lo == b.hi &&
      !filter_may_hold(filter, b.lo)) {
    return false;
  }
  if (b.has_in) {
    // An exact set is read once for a list, at the first value between the
    // min and the max, and each such value is then a binary search in it. One
    // value, as an equality has, reads the set up to its place.
    std::vector<std::string_view> keys;
    bool read = b.in.size() < 2, exact = false;
    for (const std::string &k : b.in) {
      if (!may_be_above(st, desc, k, true) ||
          !may_be_below(st, desc, k, true)) {
        continue;
      }
      if (!read) {
        exact = exact_keys(filter, keys);
        read = true;
      }
      if (exact ? std::binary_search(keys.begin(), keys.end(),
                                     std::string_view(k))
                : filter_may_hold(filter, k)) {
        return true;
      }
    }
    return false;
  }
  return true;
} catch (...) {
  return true;
}
