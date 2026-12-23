/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * annex.cc -- the annex of a column store table's RG version
 * (../../COLANNEX_PLAN.md): its values past col_max_value bytes, and
 * the annex pointer a CG holds in place of each.
 *
 * The annex pointer, annex_ptr_len bytes, little-endian:
 *
 *   0       mark, varlena_toast
 *   1       vartag, annex_tag
 *   2..5    size: the value's length, its varlena header left out
 *   6..13   storeid
 *   14..21  rg_id
 *   22      ver
 *   23..30  address: the annex address of the value's record
 *
 * The annex: records end to end from address 0, each a CRC32C of the
 * value, 4 bytes little-endian, then the value's bytes. File
 * "annex.<n>" of the file set is a header, the magic, then the
 * addresses from n * file_bytes, file_bytes of them while a later file
 * exists; a record that does not fit goes on in the next file. The
 * magic is "SAX1" in a release build and "SAXD" in a debug build,
 * whose limits are lower (../../../BUILDING.md): one build refuses
 * the other's file. A writer and a reader take a
 * function for the file I/O, so a reader can use another cache of the
 * files; the wrappers go through sm1's file sets.
 */

#include "native.h"
#include "sm0_codec.h"
#include "sm0_crc.h"
#include "sm2.h"

#include <algorithm>
#include <string>

namespace {

/* An annex file's magic, this build's and the other's. */
#ifdef NDEBUG
constexpr uint32_t annex_magic = 0x53415831;       /* "SAX1" */
constexpr uint32_t annex_other_magic = 0x53415844; /* "SAXD" */
#else
constexpr uint32_t annex_magic = 0x53415844;       /* "SAXD" */
constexpr uint32_t annex_other_magic = 0x53415831; /* "SAX1" */
#endif
static_assert(sm2::annex_header_len == 4);

/*
 * Append bytes to the annex w at its end, w.size, each part to the
 * file its addresses are in, a new file's header first: 0, or -1 with
 * the error set.
 */
int append_at_end(sm2::annex_writer_t &w, std::string_view bytes) {
  while (!bytes.empty()) {
    uint32_t n = static_cast<uint32_t>(w.size / w.file_bytes);
    uint64_t room = w.file_bytes - w.size % w.file_bytes;
    if (room == w.file_bytes) {
      std::string header;
      sm0::put_be32(header, annex_magic);
      if (w.append(n, header) != 0) {
        return -1;
      }
    }
    std::string_view part =
        bytes.substr(0, std::min<uint64_t>(room, bytes.size()));
    if (w.append(n, part) != 0) {
      return -1;
    }
    w.size += part.size();
    bytes.remove_prefix(part.size());
  }
  return 0;
}

/*
 * Check the header of annex file n, read by read: 0, or -1 with
 * SM_ERR_CORRUPT if its magic is not this build's.
 */
int check_header(const sm2::annex_read_fn &read, uint32_t n) {
  std::string header;
  if (read(n, 0, sm2::annex_header_len, header) != 0) {
    return -1;
  }
  if (header.size() != sm2::annex_header_len) {
    return sm1::seterr(sm1::SM_ERR_CORRUPT, "annex: a header cut short");
  }
  uint32_t magic = sm0::get_be32(header.data());
  if (magic == annex_magic) {
    return 0;
  }
  if (magic == annex_other_magic) {
#ifdef NDEBUG
    return sm1::seterr(sm1::SM_ERR_CORRUPT,
                       "annex: file made by a debug build");
#else
    return sm1::seterr(sm1::SM_ERR_CORRUPT,
                       "annex: file made by a release build");
#endif
  }
  return sm1::seterr(sm1::SM_ERR_CORRUPT, "annex: bad magic");
}

} // namespace

namespace sm2 {

/* The annex pointer p as a varlena; see sm2.h. */
std::string make_annex_ptr(const annex_ptr_t &p) {
  std::string v, word;
  v += varlena_toast;
  v += static_cast<char>(annex_tag);
  store_le(p.size, word);
  v += word;
  store_le(p.storeid, word);
  v += word;
  store_le(p.rg_id, word);
  v += word;
  v += static_cast<char>(p.ver);
  store_le(p.address, word);
  v += word;
  return v;
}

/* The annex pointer the varlena v is; see sm2.h. */
bool parse_annex_ptr(std::string_view v, annex_ptr_t &out) {
  if (v.size() != annex_ptr_len || v[0] != varlena_toast ||
      static_cast<uint8_t>(v[1]) != annex_tag) {
    return false;
  }
  out.size = load_le<uint32_t>(v.substr(2, 4));
  out.storeid = load_le<uint64_t>(v.substr(6, 8));
  out.rg_id = load_le<uint64_t>(v.substr(14, 8));
  out.ver = static_cast<uint8_t>(v[22]);
  out.address = load_le<uint64_t>(v.substr(23, 8));
  return true;
}

/* The name of annex file n; see sm2.h. */
std::string annex_file_name(uint32_t n) { return "annex." + std::to_string(n); }

/*
 * Append value's record to the annex w; see sm2.h.
 * 1. Refuse a value past annex_max_value.
 * 2. Its pointer names the record at w.size, the annex's end.
 * 3. Append the CRC32C, then the value, crossing into the next file
 *    where one is full.
 */
int annex_add(annex_writer_t &w, std::string_view value, std::string &ptr) {
  // 1. Too long.
  if (value.size() > annex_max_value) {
    return sm1::seterr(sm1::SM_ERR_INVALID, "annex: a value of " +
                                                std::to_string(value.size()) +
                                                " bytes, past 1 GB");
  }
  // 2. The pointer.
  annex_ptr_t p{static_cast<uint32_t>(value.size()), w.storeid, w.rg_id, w.ver,
                w.size};
  // 3. The record.
  std::string crc;
  store_le(sm0::crc32c(value), crc);
  if (append_at_end(w, crc) != 0 || append_at_end(w, value) != 0) {
    return -1;
  }
  ptr = make_annex_ptr(p);
  return 0;
}

/*
 * Read the value an annex pointer names; see sm2.h.
 * 1. Refuse a pointer that annex_add makes none of, before any memory
 *    is reserved: a value past annex_max_value, a version past sm1's
 *    last, or a record past the last address or the last file number.
 * 2. Read the record, 4 + p.size bytes at p.address, each part from
 *    the file its addresses are in, past its header, which is checked.
 * 3. Check its CRC32C against the value's bytes, and keep the value.
 */
int annex_read(const annex_ptr_t &p, const annex_read_fn &read,
               std::string &out, uint64_t file_bytes) {
  out.clear();
  // 1. A pointer no annex makes.
  uint64_t left = uint64_t{4} + p.size;
  if (p.size > annex_max_value || p.ver > sm1::fileset_last_ver ||
      p.address > UINT64_MAX - left ||
      (p.address + left - 1) / file_bytes > UINT32_MAX) {
    return sm1::seterr(
        sm1::SM_ERR_CORRUPT,
        "annex: a pointer of RG " + std::to_string(p.rg_id) +
            " names no record: version " + std::to_string(p.ver) + ", " +
            std::to_string(p.size) + " bytes at " + std::to_string(p.address));
  }
  // 2. The record.
  std::string record, part;
  uint64_t address = p.address;
  record.reserve(left);
  while (left > 0) {
    uint32_t n = static_cast<uint32_t>(address / file_bytes);
    uint64_t offset = address % file_bytes;
    uint64_t take = std::min(left, file_bytes - offset);
    if (check_header(read, n) != 0 ||
        read(n, annex_header_len + offset, take, part) != 0) {
      return -1;
    }
    if (part.size() != take) {
      return sm1::seterr(sm1::SM_ERR_CORRUPT, "annex: a record cut short");
    }
    record += part;
    address += take;
    left -= take;
  }
  // 3. Its CRC32C.
  std::string_view value = std::string_view(record).substr(4);
  if (load_le<uint32_t>(std::string_view(record).substr(0, 4)) !=
      sm0::crc32c(value)) {
    return sm1::seterr(sm1::SM_ERR_CORRUPT,
                       "annex: the record of RG " + std::to_string(p.rg_id) +
                           " version " + std::to_string(p.ver) + " at " +
                           std::to_string(p.address) +
                           " does not match its CRC32C");
  }
  record.erase(0, 4);
  out = std::move(record);
  return 0;
}

/* A writer through sm1::fileset_append; see sm2.h. */
annex_writer_t annex_writer(sm1::session_t *session, uint64_t storeid,
                            uint64_t rg_id, uint32_t ver) {
  annex_writer_t w;
  w.storeid = storeid;
  w.rg_id = rg_id;
  w.ver = ver;
  w.append = [=](uint32_t n, std::string_view bytes) {
    return sm1::fileset_append(session, storeid, rg_id, ver, annex_file_name(n),
                               bytes);
  };
  return w;
}

/* The value an annex pointer names, through sm1; see sm2.h. */
int annex_fetch(sm1::session_t *session, const annex_ptr_t &p,
                std::string &out) {
  return annex_read(
      p,
      [&](uint32_t n, uint64_t offset, uint64_t length, std::string &bytes) {
        return sm1::fileset_read(session, p.storeid, p.rg_id, p.ver,
                                 annex_file_name(n), offset, length, bytes);
      },
      out);
}

} // namespace sm2
