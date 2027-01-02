/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * error.cc -- the per-thread error state behind sm0::errnum(),
 * sm0::errmsg(), sm0::retryable(), sm0::seterr(),
 * sm0::reseterr(), sm0::errdup(), sm0::setdup(),
 * sm0::errattnum(), sm0::setattnum() and sm0::errname().
 *
 * The message is formatted eagerly, with std::format, straight
 * into a thread-local buffer: nothing is allocated, so the SSI
 * retry loops of ../DBMGR.md §11 stay cheap. Formatting
 * lazily waits until a profile says it matters.
 */

#include "sm0_error.h"

#include <errno.h>
#include <string.h>

#include <cstddef>

namespace {

/* Large enough for any message plus a path of PATH_MAX. */
constexpr size_t errmsg_size = 4096 + 256;

thread_local sm0::errnum_t t_errno = sm0::SM_OK;
thread_local char t_errmsg[errmsg_size] = "no error";
thread_local sm0::dupkey_t t_dup;
thread_local int32_t t_attnum = -1;

} // namespace

namespace sm0 {

/* Record e and format its message into the thread's buffer. */
int set_error_v(errnum_t e, std::string_view fmt, std::format_args args) {
  // Format the message into the thread-local buffer.
  format_into(t_errmsg, sizeof(t_errmsg), fmt, args);
  // Record the error code, which knows of no duplicate or column yet.
  t_errno = e;
  t_dup = {};
  t_attnum = -1;
  return -1;
}

/* Map a system errno onto the errnum_t it corresponds to. */
int set_errno_error(int err, const char *what) {
  errnum_t e;
  // Classify the errno.
  switch (err) {
  case ENOENT:
    e = SM_ERR_NOTFOUND;
    break;
  case EEXIST:
    e = SM_ERR_EXISTS;
    break;
  case EACCES:
  case EPERM:
  case EROFS:
    e = SM_ERR_PERMISSION;
    break;
  case ENOSPC:
  case EDQUOT:
    e = SM_ERR_DISKFULL;
    break;
  case ENOMEM:
    e = SM_ERR_NOMEM;
    break;
  case ENOTDIR:
  case ENAMETOOLONG:
    e = SM_ERR_INVALID;
    break;
  default:
    e = SM_ERR_IO;
    break;
  }
  // Record the code with the call and the system's message.
  return set_error(e, "{}: {}", what, errno_text(err));
}

namespace {

/* XSI's strerror_r: 0, its message in buf. Unused under glibc's GNU one. */
[[maybe_unused]] const char *errno_text_of(int rc, const char *buf) {
  return 0 == rc ? buf : "unknown error";
}

/* GNU's strerror_r: its message, in buf or a static string. */
const char *errno_text_of(const char *msg, const char *) { return msg; }

} // namespace

/* The system's message for errno value err; see sm0_error.h. */
std::string errno_text(int err) {
  char buf[256];
  // strerror_r, as strerror's buffer is shared by every thread; its
  // return type says which of the two it is.
  return errno_text_of(strerror_r(err, buf, sizeof(buf)), buf);
}

/* Reject a NULL, empty, or over-long name. */
int check_name(const char *name, size_t max, const char *what) {
  // Reject a NULL name.
  if (!name) {
    return set_error(SM_ERR_INVALID, "{} name is NULL", what);
  }
  // Measure it, stopping just past the limit.
  size_t n = strnlen(name, max + 1);
  // Reject an empty or over-long name.
  if (n == 0 || n > max) {
    return set_error(SM_ERR_INVALID, "{} name must be 1..{} bytes", what, max);
  }
  return 0;
}

/* Copy a name argument into out, refusing an embedded NUL. */
int copy_name(std::string_view name, const char *what, std::string &out) {
  // A NUL would end the name early in every C-string use of it.
  if (name.find('\0') != std::string_view::npos) {
    return set_error(SM_ERR_INVALID, "{} name holds a NUL byte", what);
  }
  // Copy it, terminated.
  out.assign(name);
  return 0;
}

/* The last error raised on this thread. */
errnum_t errnum() { return t_errno; }

/* The message for the last error raised on this thread. */
const char *errmsg() { return t_errmsg; }

/* 1 if the last error on this thread is retryable, else 0. */
int retryable() {
  // Only these three errors leave the work retryable.
  return t_errno == SM_ERR_CONFLICT || t_errno == SM_ERR_SERIALIZATION ||
         t_errno == SM_ERR_DEADLOCK;
}

/* Record code and a copy of msg, cut to fit, as this thread's error. */
int seterr(errnum_t code, std::string_view msg) {
  // Copy what fits, leaving room for the terminating NUL.
  size_t n =
      msg.size() < sizeof(t_errmsg) - 1 ? msg.size() : sizeof(t_errmsg) - 1;
  // memmove, not memcpy: msg may lie in this buffer, as when a caller
  // passes errmsg(), or a part of it, back to keep or trim the last
  // message, and memcpy of bytes that overlap is undefined behavior.
  memmove(t_errmsg, msg.data(), n);
  t_errmsg[n] = '\0';
  // Record the error code, which knows of no duplicate or column yet.
  t_errno = code;
  t_dup = {};
  t_attnum = -1;
  return -1;
}

/* Clear this thread's error back to SM_OK and "no error". */
void reseterr() {
  // Restore the state a thread starts with.
  static constexpr char none[] = "no error";
  memcpy(t_errmsg, none, sizeof(none));
  t_errno = SM_OK;
  t_dup = {};
  t_attnum = -1;
}

/* Where this thread's last error, a duplicate key, met its key. */
const dupkey_t &errdup() { return t_dup; }

/* Record d with this thread's error, a duplicate key. */
void setdup(const dupkey_t &d) { t_dup = d; }

/* The column this thread's last error, a NULL refused, names. */
int32_t errattnum() { return t_attnum; }

/* Record attnum with this thread's error, a NULL refused. */
void setattnum(int32_t attnum) { t_attnum = attnum; }

/* The name of this thread's error code, without its SM_ prefix. */
const char *errname() {
  // One name per code, indexed by its stable value.
  static constexpr const char *names[] = {
      "OK",
      "ERR_INVALID",
      "ERR_NOTRANS",
      "ERR_INTRANS",
      "ERR_PREPARED",
      "ERR_NOSAVEPOINT",
      "ERR_NOTFOUND",
      "ERR_DUPKEY",
      "ERR_EXISTS",
      "ERR_INUSE",
      "ERR_CONFLICT",
      "ERR_SERIALIZATION",
      "ERR_DEADLOCK",
      "ERR_CORRUPT",
      "ERR_IO",
      "ERR_NOMEM",
      "ERR_DISKFULL",
      "ERR_PERMISSION",
      "ERR_VERSION",
      "ERR_UPDATED",
      "ERR_KEYTOOLONG",
      "ERR_EXCEPTION",
      "ERR_ROWTOOLONG",
      "ERR_BLOCKED",
      "ERR_NOTNULL",
      "ERR_UNDOLIMIT",
      "ERR_SELFMODIFIED",
      "ERR_READONLY",
      "ERR_INTERRUPTED",
      "ERR_NOFDS",
      "ERR_DOOMED",
      "ERR_SCANCLOSED",
      "ERR_MOVED",
      "ERR_SEALED",
      "ERR_UNSUPPORTED",
      "ERR_VALUETOOLONG",
  };
  static_assert(sizeof(names) / sizeof(names[0]) == SM_ERR_LAST + 1,
                "every error code needs its name");
  // A value outside the table was never a code.
  size_t i = static_cast<size_t>(t_errno);
  return i < sizeof(names) / sizeof(names[0]) ? names[i] : "ERR_UNKNOWN";
}

/* The flags this level was built with; see sm0.h. */
const char *build_flags() {
#ifdef SM0_BUILD_FLAGS
  return SM0_BUILD_FLAGS;
#else
  return "unknown";
#endif
}

} // namespace sm0
