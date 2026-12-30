/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * tuple.cc -- the tuple codec (TUPLE.md, VARLENA.md; why in
 * TUPLE.md §10, §11):
 *
 *   [ header | null bitmap | fixed part | var data ]
 *
 * The header is 2 bytes: natts, the row's attribute count, and
 * whether an attribute is null. The null bitmap, there only if one
 * is, has a bit set for each null. The fixed part holds an entry
 * for each attribute, in schema order, end to end with no padding:
 * a fixed-width datum itself, or a variable-width one's slot, where
 * its varlena starts, counted from the tuple's start, 2 bytes, since
 * no tuple is longer than 65535 bytes. A null's entry is as wide,
 * all zeros. The var data holds the varlenas that are not null,
 * PostgreSQL's, each in its shortest form, in schema order and end
 * to end; a varlena's header gives its length. So an attribute's
 * entry is at the same offset in every row: tup_desc_t holds each
 * one's off[], and its kind, how to read it.
 *
 * A TOAST pointer of sm2's own is stored as it is (rel/toast.cc
 * moves the datum out of line). Compression is not built: a
 * compressed varlena, or another's TOAST pointer, is refused rather
 * than misread.
 */

#include "native.h"
#include "sm2.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>

namespace {

/*
 * The header, 2 bytes: the attribute count in its low 13 bits, two
 * bits that must be 0, and whether there is a null bitmap.
 */
constexpr size_t header_len = 2;
constexpr uint16_t natts_mask = 0x1FFF;
constexpr uint16_t reserved = 0x6000;
constexpr uint16_t has_nulls = 0x8000;
static_assert(sm2::max_natts == natts_mask);

/* A variable attribute's slot: 2 bytes reach any byte of a tuple. */
constexpr size_t slot_width = 2;

/*
 * The fewest attributes of a run (tup_desc_t): in a shorter one, the
 * start of the run's loop costs more than the loop saves.
 */
constexpr size_t min_run = 8;

/* The longest datum a 1-byte varlena header holds. */
constexpr size_t short_max = 126;

/*
 * The length of the varlena whose header starts v, in len,
 * trusting it past v; or why the header is not one this codec can
 * store or read: none, one cut short, a compressed one or a
 * TOAST pointer that is not sm2's. sm2's own pointers are each as
 * long as every one of its vartag is: a TOAST pointer toast_ptr_len,
 * an annex pointer annex_ptr_len.
 */
const char *varlena_header(std::string_view v, size_t &len) {
  if (v.empty()) {
    return "a varlena without its header";
  }
  uint8_t first = static_cast<uint8_t>(v[0]);
  if (first == static_cast<uint8_t>(sm2::varlena_toast)) {
    uint8_t tag = v.size() < 2 ? 0 : static_cast<uint8_t>(v[1]);
    if (tag == sm2::toast_tag) {
      len = sm2::toast_ptr_len;
    } else if (tag == sm2::annex_tag) {
      len = sm2::annex_ptr_len;
    } else {
      return "a TOAST pointer that is not sm2's";
    }
    return nullptr;
  }
  if (first & 0x01) {
    len = first >> 1;
  } else {
    if (v.size() < 4) {
      return "a varlena cut short in its 4-byte header";
    }
    uint32_t header = sm2::load_le<uint32_t>(v.substr(0, 4));
    if ((header & 0x03) == 0x02) {
      return "a compressed varlena, which sm2 cannot store or read yet";
    }
    len = header >> 2;
    if (len < 4) {
      return "a varlena whose length is shorter than its header";
    }
  }
  return nullptr;
}

/*
 * The length of the varlena at the start of v, from its header,
 * in len; or why it is not a varlena this codec can store or
 * read, as varlena_header says, or one whose length is past v's
 * end.
 */
const char *varlena_extent(std::string_view v, size_t &len) {
  if (const char *why = varlena_header(v, len)) {
    return why;
  }
  if (len > v.size()) {
    return "a varlena that runs past the tuple's end";
  }
  return nullptr;
}

/* The shortest varlena length for a datum of n bytes. */
size_t varlena_len(size_t n) { return n + (n <= short_max ? 1 : 4); }

/*
 * The length a tuple stores the varlena v in: its shortest form,
 * or a TOAST pointer as it is.
 */
size_t stored_len(std::string_view v) {
  return sm2::varlena_is_toast(v) ? v.size()
                                  : varlena_len(sm2::varlena_payload(v).size());
}

/*
 * Fail with SM_ERR_CORRUPT: the tuple is malformed. Out of line
 * and cold, so a read that finds nothing wrong builds no message.
 */
[[gnu::cold, gnu::noinline]] int corrupt(const char *why) {
  return sm1::seterr(sm1::SM_ERR_CORRUPT, std::string("tuple: ") + why);
}

/* Fail with SM_ERR_CORRUPT: a tuple ends within its fixed part. */
int cut_short() { return corrupt("cut short in its fixed part"); }

/*
 * Fail with SM_ERR_INVALID: the call's arguments are wrong. Cold,
 * as corrupt().
 */
[[gnu::cold, gnu::noinline]] int invalid(std::string_view why) {
  return sm1::seterr(sm1::SM_ERR_INVALID, "tuple: " + std::string(why));
}

/* True if bit i of bitmap is set. */
bool bit(const char *bitmap, size_t i) {
  return (static_cast<uint8_t>(bitmap[i / 8]) >> (i % 8)) & 1;
}

/* Fail with SM_ERR_INVALID: attribute bad was refused. Cold, as corrupt(). */
[[gnu::cold, gnu::noinline]] int refused(size_t bad) {
  return invalid("attribute " + std::to_string(bad) +
                 " has no type, or a typmod its type refuses");
}

/* Fail with SM_ERR_INVALID if desc has an attribute it refused. */
int check_desc(const sm2::tup_desc_t &desc) {
  return desc.bad == SIZE_MAX ? 0 : refused(desc.bad);
}

/* A tuple's parts, located and checked against the schema. */
struct parsed_t {
  std::string_view tuple;
  size_t natts = 0;
  const char *nulls = nullptr; /* the null bitmap, or nullptr */
  size_t fixed = 0;            /* where the fixed part starts */
};

/* The width of attribute i's entry in the fixed part. */
size_t entry_width(const sm2::tup_desc_t &desc, size_t i) {
  int32_t w = desc.width[i];
  return w > 0 ? static_cast<size_t>(w) : slot_width;
}

/* The 2 bytes at pos in tuple, the header or a slot, within it. */
uint16_t slot_at(std::string_view tuple, size_t pos) {
  uint16_t v;
  std::memcpy(&v, tuple.data() + pos, sizeof(v));
  return v;
}

/*
 * Locate tuple's header and null bitmap under desc, checking only
 * them: the length, the flags, natts, and that the bitmap fits.
 * t.fixed is then where the fixed part starts.
 */
int parse_head(const sm2::tup_desc_t &desc, std::string_view tuple,
               parsed_t &t) {
  t.tuple = tuple;
  // The header.
  if (tuple.size() < header_len) {
    return corrupt("cut short in its header");
  }
  if (tuple.size() > sm2::max_tup_len) {
    static_assert(65535 == sm2::max_tup_len);
    return corrupt("longer than 65535 bytes");
  }
  const uint16_t header = slot_at(tuple, 0);
  if (header & reserved) {
    return corrupt("reserved header bits are set");
  }
  size_t pos = header_len;
  const size_t natts = header & natts_mask;
  if (natts > desc.schema.size()) {
    return corrupt("more attributes than its schema has");
  }
  t.natts = natts;
  // The null bitmap, when there is one.
  if (header & has_nulls) {
    size_t len = (natts + 7) / 8;
    if (tuple.size() - pos < len) {
      return corrupt("cut short in its null bitmap");
    }
    t.nulls = tuple.data() + pos;
    pos += len;
  }
  t.fixed = pos;
  return 0;
}

/*
 * Locate tuple's parts under desc and check that they fit together
 * exactly: the header and bitmap, the fixed part, and each slot,
 * which must point where the varlena before it ends, the first
 * just past the fixed part, the last varlena ending at the tuple's
 * end.
 */
int parse(const sm2::tup_desc_t &desc, std::string_view tuple, parsed_t &t) {
  if (parse_head(desc, tuple, t) != 0) {
    return -1;
  }
  // The fixed part, an entry per attribute.
  size_t next = t.fixed + desc.off[t.natts];
  if (next > tuple.size()) {
    return cut_short();
  }
  // Each slot must point where the varlenas so far end.
  for (size_t i = 0; desc.varwidth && i < t.natts; i++) {
    if (desc.width[i] > 0 || (t.nulls && bit(t.nulls, i))) {
      continue;
    }
    if (slot_at(tuple, t.fixed + desc.off[i]) != next) {
      return corrupt("a slot that does not point to its varlena");
    }
    size_t len;
    if (const char *why = varlena_extent(tuple.substr(next), len)) {
      return corrupt(why);
    }
    next += len;
  }
  if (next != tuple.size()) {
    return corrupt("bytes past its last datum");
  }
  return 0;
}

/*
 * The datum whose bytes are at p, of an attribute read as kind: a
 * by-value one's bits, one of 2 or 4 bytes sign-extended, as every
 * datum built here is (sm2.h, datum_from_int32); else p itself.
 */
[[gnu::always_inline]] inline sm2::datum_t datum_at(sm2::attr_kind_t kind,
                                                    const char *p) {
  switch (kind) {
  case sm2::attr_kind_t::byval1:
    return static_cast<uint8_t>(*p);
  case sm2::attr_kind_t::byval2: {
    int16_t v;
    std::memcpy(&v, p, sizeof(v));
    return sm2::datum_from_int16(v);
  }
  case sm2::attr_kind_t::byval4: {
    int32_t v;
    std::memcpy(&v, p, sizeof(v));
    return sm2::datum_from_int32(v);
  }
  case sm2::attr_kind_t::byval8: {
    sm2::datum_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
  }
  default:
    return reinterpret_cast<sm2::datum_t>(p);
  }
}

/*
 * Whether a slot at pos in tuple may point to start: past its entry, to
 * a varlena the codec reads, ending within the tuple. If not, 0 and
 * SM_ERR_CORRUPT set. Out of line: varlena_at checks the common case.
 */
[[gnu::noinline]] bool varlena_ok(std::string_view tuple, size_t pos,
                                  size_t start) {
  size_t len;
  if (start < pos || start >= tuple.size()) {
    corrupt("a slot that does not point to its varlena");
    return false;
  }
  if (const char *why = varlena_extent(tuple.substr(start), len)) {
    corrupt(why);
    return false;
  }
  return true;
}

/*
 * The varlena the slot at pos in tuple points to, a slot within the
 * tuple; with check, nullptr, with SM_ERR_CORRUPT set, if the slot or
 * the varlena is not as varlena_ok says.
 */
[[gnu::always_inline]] inline const char *varlena_at(std::string_view tuple,
                                                     size_t pos, bool check) {
  const size_t start = slot_at(tuple, pos);
  const char *p = tuple.data() + start;
  if (check) {
    // A 1-byte header, not a TOAST pointer's, has the length in it.
    const uint8_t first =
        start >= pos && start < tuple.size() ? static_cast<uint8_t>(*p) : 0;
    if (!((first & 1) && first > 1 && start + (first >> 1) <= tuple.size()) &&
        !varlena_ok(tuple, pos, start)) {
      return nullptr;
    }
  }
  return p;
}

/* The tuple r reads, as tup_read_begin parsed it. */
parsed_t parsed_of(const sm2::tup_reader_t &r) {
  parsed_t t;
  t.tuple = r.tuple;
  t.natts = r.natts;
  t.nulls = r.nulls;
  t.fixed = r.fixed;
  return t;
}

/*
 * Attribute i of a row that has no entry for it, as the row was
 * written before it was added: its missing value, or null.
 */
void read_missing(const sm2::tup_desc_t &desc, size_t i, sm2::datum_t &datum,
                  bool &isnull) {
  const sm2::attribute_t &a = desc.schema[i];
  isnull = a.dropped || !a.missing;
  datum = isnull ? 0 : datum_at(desc.kind[i], a.missing->data());
}

/*
 * The datum of an attribute of t that is not null, read as kind, whose
 * entry is at pos, into datum. With check, its varlena is checked.
 */
[[gnu::always_inline]] inline int read_entry(const parsed_t &t,
                                             sm2::attr_kind_t kind, size_t pos,
                                             bool check, sm2::datum_t &datum) {
  const char *p = t.tuple.data() + pos;
  // The commonest kinds first.
  if (sm2::attr_kind_t::byval4 == kind) {
    datum = datum_at(sm2::attr_kind_t::byval4, p);
  } else if (sm2::attr_kind_t::byval8 == kind) {
    datum = datum_at(sm2::attr_kind_t::byval8, p);
  } else if (sm2::attr_kind_t::varlena == kind) {
    p = varlena_at(t.tuple, pos, check);
    datum = reinterpret_cast<sm2::datum_t>(p);
    return nullptr == p ? -1 : 0;
  } else {
    datum = datum_at(kind, p);
  }
  return 0;
}

/*
 * The datums of a run of n attributes of one by-value kind, into
 * datums. The first's entry is at p, and the others follow it, width
 * bytes apart: a loop the compiler makes vector instructions of. A
 * null's entry is zeros, so its datum is read as any other, as 0.
 */
template <sm2::attr_kind_t kind, size_t width>
void read_run(const char *p, size_t n, sm2::datum_t *__restrict datums) {
  for (size_t i = 0; i < n; i++) {
    datums[i] = datum_at(kind, p + i * width);
  }
}

/*
 * Attribute i of t, within its natts, of kind, its entry at pos, into
 * datums and isnull at that place.
 */
template <bool has_bitmap>
[[gnu::always_inline]] inline int
read_attr(const parsed_t &t, size_t i, sm2::attr_kind_t kind, size_t pos,
          bool check, sm2::datum_t *datums, bool *isnull) {
  if ((has_bitmap && bit(t.nulls, i)) || sm2::attr_kind_t::dropped == kind) {
    datums[i] = 0;
    isnull[i] = true;
    return 0;
  }
  isnull[i] = false;
  return read_entry(t, kind, pos, check, datums[i]);
}

/*
 * Attributes from to m - 1 of t, all within its natts, into datums
 * and isnull at those places: read_attrs's loop, for a tuple with a
 * null bitmap, or without one. A run (tup_desc_t) goes through a loop
 * of its own, and any other attribute is read alone.
 */
template <bool has_bitmap>
[[gnu::always_inline]] inline int
read_entries(const parsed_t &t, const sm2::tup_desc_t &desc, size_t from,
             size_t m, bool check, sm2::datum_t *datums, bool *isnull) {
  using kind_t = sm2::attr_kind_t;
  // Locals, not desc's vectors, so a store to datums is not taken to
  // change them.
  const kind_t *kind = desc.kind.data();
  const size_t *off = desc.off.data();
  const uint32_t *run_end = desc.run_end.data();
  for (size_t i = from; i < m;) {
    const size_t pos = t.fixed + off[i];
    if (0 != run_end[i]) {
      const char *p = t.tuple.data() + pos;
      const size_t end = std::min<size_t>(m, run_end[i]);
      (kind_t::byval4 == kind[i]
           ? read_run<kind_t::byval4, 4>
           : read_run<kind_t::byval8, 8>)(p, end - i, datums + i);
      for (; i < end; i++) {
        isnull[i] = has_bitmap && bit(t.nulls, i);
      }
      continue;
    }
    if (read_attr<has_bitmap>(t, i, kind[i], pos, check, datums, isnull) != 0) {
      return -1;
    }
    i++;
  }
  return 0;
}

/*
 * Attributes from to n - 1 of a parsed tuple into datums and isnull
 * at those places, as tup_decode gives each; a null's datum is 0.
 * 1. Check once that the entries lie within the tuple.
 * 2. Read each entry, at its off[], by its kind. With check, each
 *    varlena is checked; without, the caller has checked the whole
 *    tuple.
 * 3. Past the row's own attributes, read the missing values.
 */
[[gnu::always_inline]] inline int
read_attrs(const parsed_t &t, const sm2::tup_desc_t &desc, size_t from,
           size_t n, bool check, sm2::datum_t *datums, bool *isnull) {
  const size_t m = std::min(n, t.natts);
  if (from < m) {
    if (t.fixed + desc.off[m] > t.tuple.size()) {
      return cut_short();
    }
    if ((t.nulls ? read_entries<true>(t, desc, from, m, check, datums, isnull)
                 : read_entries<false>(t, desc, from, m, check, datums,
                                       isnull)) != 0) {
      return -1;
    }
  }
  for (size_t i = std::max(from, m); i < n; i++) {
    read_missing(desc, i, datums[i], isnull[i]);
  }
  return 0;
}

} // namespace

namespace sm2 {

/* How an attribute of width w is read; see sm2.h. */
static attr_kind_t kind_of(const attribute_t &a, int32_t w) {
  if (a.dropped) {
    return attr_kind_t::dropped;
  }
  if (w < 0) {
    return attr_kind_t::varlena;
  }
  if (!a.type || !a.type->byval) {
    return attr_kind_t::byref;
  }
  // A by-value type is 1, 2, 4 or 8 bytes wide.
  return 1 == w   ? attr_kind_t::byval1
         : 2 == w ? attr_kind_t::byval2
         : 4 == w ? attr_kind_t::byval4
                  : attr_kind_t::byval8;
}

/* Lay schema out: each attribute's width, kind and off[]; see sm2.h. */
tup_desc_t::tup_desc_t(std::span<const attribute_t> s) : schema(s) {
  width.reserve(s.size());
  kind.reserve(s.size());
  off.reserve(s.size() + 1);
  off.push_back(0);
  for (size_t i = 0; i < s.size(); i++) {
    int32_t w = s[i].type ? datum_width(s[i].type, s[i].typmod) : 0;
    if (w == 0 && bad == SIZE_MAX) {
      bad = i;
    }
    width.push_back(w);
    kind.push_back(kind_of(s[i], w));
    varwidth = varwidth || w < 0;
    off.push_back(off.back() + (w > 0 ? static_cast<size_t>(w) : slot_width));
  }
  // Each run of at least min_run attributes, marked from its first to
  // the last with min_run - 1 more after it.
  run_end.resize(s.size());
  for (size_t i = 0, end; i < s.size(); i = end) {
    for (end = i + 1; end < s.size() && kind[end] == kind[i]; end++) {
    }
    if (attr_kind_t::byval4 == kind[i] || attr_kind_t::byval8 == kind[i]) {
      for (size_t k = i; k + min_run <= end; k++) {
        run_end[k] = static_cast<uint32_t>(end);
      }
    }
  }
}

/* The bytes a non-null datum_t stands for; see sm2.h. */
int datum_bytes(const type_t *type, int32_t typmod, const datum_t &d,
                std::string_view &out) {
  auto bad = [](const char *why) {
    return sm1::seterr(sm1::SM_ERR_INVALID, std::string("datum: ") + why);
  };
  int32_t w = type ? datum_width(type, typmod) : 0;
  if (w == 0) {
    return bad("no type, or a typmod its type refuses");
  }
  // A by-value datum's bytes are the datum_t's own, from its start.
  if (type->byval) {
    out = std::string_view(reinterpret_cast<const char *>(&d), w);
    return 0;
  }
  const char *ptr = reinterpret_cast<const char *>(d);
  if (ptr == nullptr) {
    return bad("not null, but its pointer is null");
  }
  if (w > 0) {
    out = std::string_view(ptr, w);
    return 0;
  }
  // A varlena, whose header gives its length: 1 byte, or 4; a
  // TOAST pointer's second byte says whose it is.
  size_t len = 0;
  std::string_view head(ptr, ptr[0] == varlena_toast ? 2
                             : (ptr[0] & 0x01)       ? 1
                                                     : 4);
  if (const char *why = varlena_header(head, len)) {
    return bad(why);
  }
  out = std::string_view(ptr, len);
  return 0;
}

/* Append a varlena holding datum, in its shortest form, to out. */
static void append_varlena(std::string_view datum, std::string &out) {
  if (datum.size() <= short_max) {
    out += static_cast<char>((datum.size() + 1) << 1 | 0x01);
  } else {
    // store_le assigns, so the 4-byte header goes through head.
    std::string head;
    store_le(static_cast<uint32_t>((datum.size() + 4) << 2), head);
    out += head;
  }
  out += datum;
}

/* A varlena holding datum, in its shortest form. */
std::string make_varlena(std::string_view datum) {
  std::string v;
  append_varlena(datum, v);
  return v;
}

/* Write the varlena header into buf's room; see sm2.h. */
const char *varlena_in_room(std::string &buf) {
  size_t n = buf.size() - varlena_room;
  // The 1-byte header goes just before the datum, as make_varlena's.
  if (n <= short_max) {
    buf[varlena_room - 1] = static_cast<char>((n + 1) << 1 | 0x01);
    return buf.data() + varlena_room - 1;
  }
  std::string head;
  store_le(static_cast<uint32_t>((n + 4) << 2), head);
  std::memcpy(buf.data(), head.data(), varlena_room);
  return buf.data();
}

/* True if v is a TOAST pointer: its first byte is varlena_toast. */
bool varlena_is_toast(std::string_view v) {
  return !v.empty() && v[0] == varlena_toast;
}

/* The data of an uncompressed varlena, after its header. */
std::string_view varlena_payload(std::string_view v) {
  if (v.empty() || v[0] == varlena_toast) {
    return {};
  }
  if (static_cast<uint8_t>(v[0]) & 0x01) {
    return v.substr(1);
  }
  if (v.size() < 4 || (load_le<uint32_t>(v.substr(0, 4)) & 0x03) != 0) {
    return {};
  }
  return v.substr(4);
}

/*
 * Room for the bytes of each attribute of a tuple being encoded: on
 * the stack for at most inline_attrs attributes, so a narrow row's
 * encode allocates nothing; on the heap past that.
 */
struct attr_bytes_t {
  static constexpr size_t inline_attrs = 32;
  std::string_view m_inline[inline_attrs];
  std::vector<std::string_view> m_heap;

  /* Room for n attributes' bytes. */
  std::span<std::string_view> room(size_t n) {
    if (n <= inline_attrs) {
      return std::span<std::string_view>(m_inline, n);
    }
    m_heap.assign(n, {});
    return m_heap;
  }
};

/*
 * Check datums and isnull against desc, as tup_encode does, and
 * size the tuple they make: each attribute's bytes in attr_bytes,
 * the bytes of the nulls' entries in null_len, 0 if none is null,
 * where the var data starts in var_start and the tuple's whole
 * length in len.
 */
static int measure(const tup_desc_t &desc, std::span<const datum_t> datums,
                   std::span<const bool> isnull, attr_bytes_t &room,
                   std::span<std::string_view> &attr_bytes, size_t &null_len,
                   size_t &var_start, size_t &len) {
  if (check_desc(desc) != 0) {
    return -1;
  }
  const auto &schema = desc.schema;
  const auto &w = desc.width;
  if (datums.size() != schema.size() || isnull.size() != schema.size()) {
    return invalid("a datum and null flag for every attribute, no more");
  }
  if (datums.size() > max_natts) {
    return invalid("more than " + std::to_string(max_natts) + " attributes");
  }
  // Check each datum, and size the var data.
  null_len = 0;
  size_t var = 0;
  attr_bytes = room.room(datums.size());
  for (size_t i = 0; i < datums.size(); i++) {
    if (isnull[i]) {
      null_len += entry_width(desc, i);
      continue;
    }
    if (schema[i].dropped) {
      return invalid("attribute " + std::to_string(i) +
                     " is dropped, so its datum must be null");
    }
    // The bytes the datum_t stands for, which the tuple stores.
    if (datum_bytes(schema[i].type, schema[i].typmod, datums[i],
                    attr_bytes[i]) != 0) {
      return invalid("attribute " + std::to_string(i) + ": " +
                     std::string(sm1::errmsg()));
    }
    if (w[i] < 0) {
      var += stored_len(attr_bytes[i]);
    }
  }
  size_t head = header_len + (null_len > 0 ? (datums.size() + 7) / 8 : 0);
  var_start = head + desc.off[datums.size()];
  len = var_start + var;
  return 0;
}

/* The length of the tuple tup_encode would make; see sm2.h. */
int tup_size(const tup_desc_t &desc, std::span<const datum_t> datums,
             std::span<const bool> isnull, size_t &len, size_t &null_len) {
  attr_bytes_t room;
  std::span<std::string_view> attr_bytes;
  size_t var_start;
  return measure(desc, datums, isnull, room, attr_bytes, null_len, var_start,
                 len);
}

/* Encode datums and isnull under schema into tuple; see sm2.h. */
int tup_encode(const tup_desc_t &desc, std::span<const datum_t> datums,
               std::span<const bool> isnull, std::string &tuple) {
  attr_bytes_t room;
  std::span<std::string_view> attr_bytes;
  size_t null_len, var_start, len;
  if (measure(desc, datums, isnull, room, attr_bytes, null_len, var_start,
              len) != 0) {
    return -1;
  }
  const auto &w = desc.width;
  // A row past the limit is refused, so every slot is 2 bytes.
  if (len > max_tup_len) {
    return sm1::seterr(sm1::SM_ERR_ROWTOOLONG, "tuple: a row of " +
                                                   std::to_string(len) +
                                                   " bytes is longer than " +
                                                   std::to_string(max_tup_len));
  }
  // The tuple is written in tuple's own buffer, so a reused string
  // allocates nothing; in a scratch string if a datum's bytes lie in
  // that buffer, which the writes would overwrite.
  const auto lo = reinterpret_cast<uintptr_t>(tuple.data());
  const auto hi = lo + tuple.capacity();
  bool alias = false;
  for (size_t i = 0; i < datums.size(); i++) {
    const auto p = reinterpret_cast<uintptr_t>(attr_bytes[i].data());
    alias = alias || (!isnull[i] && p >= lo && p < hi);
  }
  std::string scratch;
  std::string &out = alias ? scratch : tuple;
  out.clear();
  out.reserve(len);
  // The header, then the null bitmap, a set bit for a null.
  std::string word;
  store_le(
      static_cast<uint16_t>(datums.size() | (null_len > 0 ? has_nulls : 0)),
      word);
  out += word;
  if (null_len > 0) {
    size_t at = out.size();
    out.append((datums.size() + 7) / 8, '\0');
    for (size_t i = 0; i < datums.size(); i++) {
      if (isnull[i]) {
        out[at + i / 8] = static_cast<char>(out[at + i / 8] | 1 << (i % 8));
      }
    }
  }
  // The fixed part: each datum, or each varlena's slot, and a null's
  // entry in zeros, so that equal rows have equal bytes.
  size_t next = var_start;
  for (size_t i = 0; i < datums.size(); i++) {
    if (isnull[i]) {
      out.append(entry_width(desc, i), '\0');
      continue;
    }
    if (w[i] > 0) {
      out += attr_bytes[i];
      continue;
    }
    store_le(static_cast<uint16_t>(next), word);
    out += word;
    next += stored_len(attr_bytes[i]);
  }
  // The var data: each varlena in its shortest form, and a TOAST
  // pointer as it is.
  for (size_t i = 0; i < datums.size(); i++) {
    if (isnull[i] || w[i] > 0) {
      continue;
    }
    if (varlena_is_toast(attr_bytes[i])) {
      out += attr_bytes[i];
    } else {
      append_varlena(varlena_payload(attr_bytes[i]), out);
    }
  }
  if (alias) {
    tuple = std::move(scratch);
  }
  return 0;
}

/* Check that tuple is one the codec could write; see sm2.h. */
int tup_check(const tup_desc_t &desc, std::string_view tuple) {
  const auto &schema = desc.schema;
  parsed_t t;
  if (check_desc(desc) != 0) {
    return -1;
  }
  // A malformed tuple handed in to be written is the caller's
  // error, not corruption in the store.
  if (parse(desc, tuple, t) != 0) {
    return sm1::seterr(sm1::SM_ERR_INVALID, std::string(sm1::errmsg()));
  }
  if (t.natts != schema.size()) {
    return invalid("an attribute count other than the schema's");
  }
  for (size_t i = 0; i < schema.size(); i++) {
    if (t.nulls && bit(t.nulls, i)) {
      const std::string_view entry =
          tuple.substr(t.fixed + desc.off[i], entry_width(desc, i));
      if (std::string_view::npos != entry.find_first_not_of('\0')) {
        return invalid("attribute " + std::to_string(i) +
                       " is null, so its entry must be zeros");
      }
    } else if (schema[i].dropped) {
      return invalid("attribute " + std::to_string(i) +
                     " is dropped, so it must be null");
    }
  }
  return 0;
}

/* Deform the first attributes of tuple into datums and isnull; see sm2.h. */
int tup_deform(const tup_desc_t &desc, std::string_view tuple,
               std::span<datum_t> datums, std::span<bool> isnull) {
  const auto &schema = desc.schema;
  if (datums.size() > schema.size() || isnull.size() != datums.size()) {
    return invalid("deform: output spans must match, at most schema size");
  }
  // Every attribute reads the whole tuple anyway, so check all of it;
  // fewer, only what is read, as tup_decode does.
  const bool whole = datums.size() == schema.size();
  parsed_t t;
  if (check_desc(desc) != 0 ||
      (whole ? parse(desc, tuple, t) : parse_head(desc, tuple, t)) != 0) {
    return -1;
  }
  return read_attrs(t, desc, 0, datums.size(), !whole, datums.data(),
                    isnull.data());
}

/* Parse tuple's header into r, at attribute 0; see sm2.h. */
int tup_read_begin(const tup_desc_t &desc, std::string_view tuple,
                   tup_reader_t &r) {
  parsed_t t;
  // Only the header and bitmap: each attribute is checked as it
  // is read (../ROWSTORE.md §6.8).
  if (check_desc(desc) != 0 || parse_head(desc, tuple, t) != 0) {
    return -1;
  }
  r = tup_reader_t{&desc, tuple, t.nulls, t.natts, t.fixed, 0};
  return 0;
}

/* The attributes cols names into datums and isnull; see sm2.h. */
int tup_read_cols(const tup_reader_t &r, std::span<const uint32_t> cols,
                  std::span<datum_t> datums, std::span<bool> isnull) {
  if (cols.empty()) {
    return 0;
  }
  const size_t last = cols.back();
  if (!r.desc || last >= r.desc->schema.size() || datums.size() <= last ||
      isnull.size() <= last) {
    return invalid("read: past the schema, or outputs too short");
  }
  const tup_desc_t &desc = *r.desc;
  const parsed_t t = parsed_of(r);
  // One bounds check: the entry of the last attribute that the row has
  // ends before any the row does not have.
  if (t.fixed + desc.off[std::min(last + 1, t.natts)] > t.tuple.size()) {
    return cut_short();
  }
  const attr_kind_t *kind = desc.kind.data();
  const size_t *off = desc.off.data();
  for (uint32_t i : cols) {
    if (i >= t.natts) {
      read_missing(desc, i, datums[i], isnull[i]);
      continue;
    }
    const size_t pos = t.fixed + off[i];
    if ((t.nulls ? read_attr<true>(t, i, kind[i], pos, true, datums.data(),
                                   isnull.data())
                 : read_attr<false>(t, i, kind[i], pos, true, datums.data(),
                                    isnull.data())) != 0) {
      return -1;
    }
  }
  return 0;
}

/* Attributes r.next to n - 1 into datums and isnull; see sm2.h. */
int tup_read(tup_reader_t &r, size_t n, std::span<datum_t> datums,
             std::span<bool> isnull) {
  if (!r.desc || n > r.desc->schema.size() || datums.size() < n ||
      isnull.size() < n) {
    return invalid("read: past the schema, or outputs too short");
  }
  int rc = read_attrs(parsed_of(r), *r.desc, r.next, n, true, datums.data(),
                      isnull.data());
  // Only a read that succeeded moves on; a failed one may be
  // retried, and fails the same way.
  if (rc == 0 && n > r.next) {
    r.next = n;
  }
  return rc;
}

/*
 * One attribute of a tuple, by ordinal, into val and isnull; see
 * sm2.h. The rest of the tuple is not validated; tup_deform and
 * tup_check do that.
 */
int tup_decode(const tup_desc_t &desc, std::string_view tuple, size_t ordinal,
               datum_t &val, bool &isnull) {
  parsed_t t;
  if (ordinal >= desc.schema.size()) {
    return invalid("attribute " + std::to_string(ordinal) +
                   " is past the schema's " +
                   std::to_string(desc.schema.size()));
  }
  // 1. The header and null bitmap, not the fixed part or the var data.
  if (check_desc(desc) != 0 || parse_head(desc, tuple, t) != 0) {
    return -1;
  }
  // 2. The row was written before the attribute was added.
  if (ordinal >= t.natts) {
    read_missing(desc, ordinal, val, isnull);
    return 0;
  }
  // 3. A null, or a dropped attribute, whatever the row holds.
  val = 0;
  isnull = true;
  const attr_kind_t kind = desc.kind[ordinal];
  if (attr_kind_t::dropped == kind || (t.nulls && bit(t.nulls, ordinal))) {
    return 0;
  }
  // 4. Its entry, a datum or a slot, within the tuple; and a slot's
  //    varlena.
  const size_t pos = t.fixed + desc.off[ordinal];
  if (pos + entry_width(desc, ordinal) > tuple.size()) {
    return cut_short();
  }
  if (read_entry(t, kind, pos, true, val) != 0) {
    return -1;
  }
  isnull = false;
  return 0;
}

/* The flags this level was built with; see sm2.h. */
const char *build_flags() {
#ifdef SM2_BUILD_FLAGS
  return SM2_BUILD_FLAGS;
#else
  return "unknown";
#endif
}

} // namespace sm2
