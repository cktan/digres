/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm_wrap.cc -- sm's calls that a test can make fail; see sm_wrap.h.
 */
#include "sm_wrap.h"

#include "sm0_error.h"

thread_local sm_wrap_t sm_wrap;

/* Count a call of the function name, and say whether it is to fail. */
static bool fails(const char *name) {
  sm_wrap.calls++;
  if (sm_wrap.calls != sm_wrap.fail_at && sm_wrap.fail_name != name)
    return false;
  sm_wrap.fail_at = 0;
  sm_wrap.fail_name.clear();
  sm_wrap.failed = name;
  sm0::set_error(static_cast<sm0::errnum_t>(sm_wrap.errnum), "{} made to fail",
                 name);
  return true;
}

/*
 * The function name of sm, with its C++ symbol, parameters and arguments:
 * the linker sends aa's calls to wrap_NAME(), and real_NAME() to sm.
 */
#define WRAP(name, symbol, params, args)                                       \
  int real_##name params __asm__("__real_" symbol);                            \
  int wrap_##name params __asm__("__wrap_" symbol);                            \
  int wrap_##name params { return fails(#name) ? -1 : real_##name args; }

WRAP(sm_begin, "_Z8sm_beginP12sm_session_t13sm_xctlevel_ti",
     (sm_session_t * s, sm_xctlevel_t level, int read_only),
     (s, level, read_only))
WRAP(sm_dbid, "_Z7sm_dbidP8sm_env_tPKcPm",
     (sm_env_t * env, const char *name, uint64_t *out), (env, name, out))
WRAP(sm_opendb, "_Z9sm_opendbP8sm_env_tPKcPK12sm_options_tPP12sm_session_t",
     (sm_env_t * env, const char *name, const sm_options_t *opt,
      sm_session_t **out),
     (env, name, opt, out))
WRAP(sm_nextseq, "_Z10sm_nextseqP12sm_session_tPKcPm",
     (sm_session_t * s, const char *name, uint64_t *out), (s, name, out))
WRAP(sm_cat_table_oid, "_Z16sm_cat_table_oidP12sm_session_tmPKcPmRb",
     (sm_session_t * s, uint64_t nsp, const char *name, uint64_t *oid,
      bool &found),
     (s, nsp, name, oid, found))
WRAP(sm_tbl_open, "_Z11sm_tbl_openP12sm_session_tm13sm_lockmode_tPP8sm_tbl_t",
     (sm_session_t * s, uint64_t oid, sm_lockmode_t mode, sm_tbl_t **out),
     (s, oid, mode, out))
WRAP(sm_tbl_read, "_Z11sm_tbl_readP8sm_tbl_tRK12sm_row_key_tPPKvPmRb",
     (sm_tbl_t * t, const sm_row_key_t &key, const void **tuple, size_t *len,
      bool &found),
     (t, key, tuple, len, found))
WRAP(sm_tbl_deform, "_Z13sm_tbl_deformP8sm_tbl_tPKvmPmPbm",
     (sm_tbl_t * t, const void *tuple, size_t len, sm_datum_t *values,
      bool *isnull, size_t n),
     (t, tuple, len, values, isnull, n))
WRAP(sm_tbl_insert, "_Z13sm_tbl_insertP8sm_tbl_tPKmPKbmPm",
     (sm_tbl_t * t, const sm_datum_t *values, const bool *isnull, size_t n,
      uint64_t *id),
     (t, values, isnull, n, id))
WRAP(sm_tbl_update,
     "_Z13sm_tbl_updateP8sm_tbl_tRK12sm_row_key_tPKmPKbmP12sm_pin_ref_tPPKvPm",
     (sm_tbl_t * t, const sm_row_key_t &key, const sm_datum_t *values,
      const bool *isnull, size_t n, sm_pin_ref_t *ref, const void **old,
      size_t *len),
     (t, key, values, isnull, n, ref, old, len))
WRAP(sm_tbl_delete,
     "_Z13sm_tbl_deleteP8sm_tbl_tRK12sm_row_key_tP12sm_pin_ref_tPPKvPm",
     (sm_tbl_t * t, const sm_row_key_t &key, sm_pin_ref_t *ref,
      const void **old, size_t *len),
     (t, key, ref, old, len))
WRAP(sm_row_scanopen, "_Z15sm_row_scanopenP8sm_tbl_tPP13sm_row_scan_t",
     (sm_tbl_t * t, sm_row_scan_t **out), (t, out))
WRAP(sm_row_scannxt, "_Z14sm_row_scannxtP13sm_row_scan_tPmPPKvS1_Rb",
     (sm_row_scan_t * scan, uint64_t *id, const void **tuple, size_t *len,
      bool &found),
     (scan, id, tuple, len, found))
WRAP(sm_type_in,
     "_Z10sm_type_inPK9sm_type_tiPKcmPmRNSt7__cxx1112basic_stringIcSt11char_"
     "traitsIcESaIcEEE",
     (const sm_type_t *type, int32_t typmod, const char *text, size_t len,
      sm_datum_t *val, std::string &buf),
     (type, typmod, text, len, val, buf))
WRAP(sm_type_out,
     "_Z11sm_type_outPK9sm_type_timRNSt7__cxx1112basic_stringIcSt11char_"
     "traitsIcESaIcEEE",
     (const sm_type_t *type, int32_t typmod, sm_datum_t val, std::string &text),
     (type, typmod, val, text))

/* sm_commit() likewise, and on_commit after one that succeeds. */
int real_sm_commit(sm_session_t *session) __asm__(
    "__real__Z9sm_commitP12sm_session_t");
int wrap_sm_commit(sm_session_t *session) __asm__(
    "__wrap__Z9sm_commitP12sm_session_t");
int wrap_sm_commit(sm_session_t *session) {
  if (fails("sm_commit") || 0 != real_sm_commit(session))
    return -1;
  if (sm_wrap.on_commit)
    sm_wrap.on_commit();
  return 0;
}
