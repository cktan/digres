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
 */

#include "native.h"
#include "sm2.h"

#include <string>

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

} // namespace sm2
