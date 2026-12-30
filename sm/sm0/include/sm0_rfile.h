/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm0_rfile.h -- row files: temporary files, written in order and read
 * back in order (../../RFILE.md). The design and the code are those of
 * hop's rfile.c and rfilereg.c (the author's), on sm0's virtual files.
 *
 * A registry has one of two modes, which all its files share:
 *
 *              record mode (the default)   raw mode (opt.raw = true)
 *   a file is  records, each with a        the bytes the caller writes,
 *              header rfile makes          and no more
 *   write      rfile_emplace, rfile_put    rfile_write
 *   read       rfilescan_next              rfilescan_peek, _consume
 *   spill      spill_emplace, spill_put    spill_write
 *   used by    the tests alone, today      the Sort and fx
 *
 * Every other call is for both modes. A write or a read of the other mode
 * fails with SM_ERR_INVALID; rfilescan_consume alone does not check.
 *
 * In record mode:
 *
 *   sm0::rfile_options_t opt;
 *   opt.dir = dir;
 *   sm0::rfile_registry_ptr_t reg;
 *   sm0::rfile_registry_open(opt, reg);
 *   int id;
 *   sm0::rfile_new(reg, id);
 *   sm0::rfile_t *f = nullptr;
 *   sm0::rfile_open(reg, id, f);
 *   void *dest;
 *   sm0::rfile_emplace(f, len, hval, dest);   // then memcpy len bytes
 *   sm0::rfilescan_t *scan = nullptr;
 *   sm0::rfilescan_start(f, scan);
 *   while (0 == sm0::rfilescan_next(scan, rec, len, hval)) { ... }
 *   sm0::rfile_close(f, false);
 *                                             // reg goes: every file
 *                                             // left is deleted
 *
 * In raw mode, with opt.raw = true before rfile_registry_open:
 *
 *   sm0::rfile_write(f, data, n);
 *   while (0 == sm0::rfilescan_peek(scan, want, data, avail) &&
 *          avail >= want) {
 *     ...                                     // find the record's end
 *     sm0::rfilescan_consume(scan, n);
 *   }
 *
 * A record of record mode is bytes and a 64-bit hash the caller gives,
 * which a spill routes by. In raw mode the caller frames its own records.
 * A registry owns the files of one user, on one thread: its virtual fds
 * are one cache (sm_vfd.h), which takes no lock. A call returns 0, or -1 with
 * the thread's error set; rfilescan_next returns 1 past the last record.
 * Nothing here throws.
 */
#ifndef SM0_RFILE_H
#define SM0_RFILE_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace sm0 {

struct rfile_registry_t;
struct rfile_t;
struct rfilescan_t;

/*
 * A registry is shared: every open file, scan and spill holds it, so it
 * lives until the last of them goes, and then deletes every file left.
 */
using rfile_registry_ptr_t = std::shared_ptr<rfile_registry_t>;

/*
 * A host's hook on the bytes the files hold, for a limit on them and a
 * log of them. grow is called before a file grows by bytes: a nonzero
 * return refuses, and the write fails with SM_ERR_DISKFULL. gone is
 * called when a file that was made is deleted, with the bytes grow
 * allowed it, which is its size unless a write failed. It must not fail. Both
 * run on the registry's thread.
 */
using rfile_grow_fn = int (*)(void *ctx, uint64_t bytes);
using rfile_gone_fn = void (*)(void *ctx, const char *path, uint64_t bytes);

/* How a registry makes its files. Only dir has no default. */
struct rfile_options_t {
  /* The directory of the files, made when the first file is. */
  std::string dir;
  /* A file's name is prefix-pid-registry-id. */
  std::string prefix = "rfile";
  /* A write buffer and a read buffer start at this size, in bytes. */
  size_t buffer_bytes = 256 << 10;
  /* The real fds the registry's files hold: a file closed for want of
   * one reopens at its next use. At least 1. */
  int fd_share = 4;
  /*
   * The mode: false for record mode, true for raw mode (the table at the
   * top of this file). In raw mode the files hold the bytes the caller
   * writes and no more: the caller frames its own records, as the Sort
   * does with its lengths, and finds their ends on reading.
   */
  bool raw = false;
  /* The host's hooks, both optional, and their argument. */
  rfile_grow_fn grow = nullptr;
  rfile_gone_fn gone = nullptr;
  void *hook_ctx = nullptr;
};

/*
 * Record mode: the longest record, in bytes. A record's header, 16
 * bytes, and its padding to 8 are on top of it.
 */
constexpr uint32_t RFILE_MAX_RECORD = 1u << 30;

/*
 * Make a registry. It makes no file and no directory until a file has
 * bytes to write. Letting go of the last reference deletes every file of
 * it, and closes its fds.
 *
 * Errors: SM_ERR_INVALID (no dir, or a share under 1).
 */
int rfile_registry_open(const rfile_options_t &options,
                        rfile_registry_ptr_t &out);

/*
 * Close the real fds the registry's files hold. The files stay, and
 * reopen at their next use: a user with many registries gives its fds
 * back between uses.
 */
void rfile_registry_release_fds(rfile_registry_t *reg);

/*
 * A reference to the registry, for a holder that must keep it alive: a
 * spill does. reg must be a registry made by rfile_registry_open.
 */
rfile_registry_ptr_t rfile_registry_ref(rfile_registry_t *reg);

/* The directory of the registry's files. */
const std::string &rfile_registry_dir(const rfile_registry_t *reg);

/*
 * Add a file, empty. Its id is 1 or more, and names it as long as the
 * registry lives. The file on disk is made at its first flush.
 */
int rfile_new(rfile_registry_t *reg, int &id);

/*
 * Delete the file of id, as if it had never had a byte. Nothing may
 * have it open.
 */
void rfile_drop(rfile_registry_t *reg, int id);

/* The bytes of the file of id that are written, not those in a buffer. */
uint64_t rfile_bytes(const rfile_registry_t *reg, int id);

/*
 * Open the file of id, to append to it, and to scan it. One handle at a
 * time writes to a file: a second may be opened to read, or to write
 * after the first is closed.
 *
 * Errors: SM_ERR_INVALID (no such id).
 */
int rfile_open(rfile_registry_t *reg, int id, rfile_t *&out);

/* The id of an open file. */
int rfile_id(const rfile_t *file);

/*
 * RAII for a handle: letting go of it closes it, as rfile_close(file,
 * false) does: the file stays, flushed, and an error of the flush is lost.
 * To see the error, or to delete the file, call rfile_close on release().
 */
struct rfile_closer_t {
  void operator()(rfile_t *file) const;
};
using rfile_ptr_t = std::unique_ptr<rfile_t, rfile_closer_t>;

/*
 * Record mode: make room for a record of len bytes, 1 to
 * RFILE_MAX_RECORD, with the hash hval, and give its place in dest. The
 * caller must copy the record there before any other call on the file.
 *
 * In both modes, a write that fails here, in rfile_write, rfile_flush or
 * rfile_close is the file's for good, as it lost rows: each later write, flush
 * and close that keeps the file fails with the same error. The file is then
 * good for a close that deletes it, or rfile_drop.
 *
 * Errors: SM_ERR_INVALID (len, or raw mode), SM_ERR_IO,
 * SM_ERR_DISKFULL, and the errors of a virtual fd.
 */
int rfile_emplace(rfile_t *file, uint32_t len, uint64_t hval, void *&dest);

/* Record mode: add a copy of record: emplace, and copy. */
int rfile_put(rfile_t *file, std::string_view record, uint64_t hval);

/*
 * Raw mode: add n bytes at the end of the file, through the write
 * buffer. A write over the buffer goes out as it is, after the buffer.
 * One of 0 bytes adds nothing, and data may then be NULL.
 *
 * Errors: SM_ERR_INVALID (record mode), and the errors of rfile_emplace.
 */
int rfile_write(rfile_t *file, const void *data, size_t n);

/*
 * Write what the buffer holds. A file is flushed by close, and by a
 * read of the bytes the buffer holds only if it must be: a scan on the
 * same handle reads them from the buffer.
 */
int rfile_flush(rfile_t *file);

/*
 * Close the handle, and every scan of it. With dispose false the file
 * stays, flushed, to be opened again by its id; the call fails if the
 * flush does, and the handle is closed anyway. With dispose true the
 * file is deleted, and the call does not fail.
 */
int rfile_close(rfile_t *file, bool dispose);

/*
 * Start a scan at the start of the file. Any number of scans may run on a
 * handle, and read what the writer has put so far, and what it puts
 * after.
 */
int rfilescan_start(rfile_t *file, rfilescan_t *&out);

/*
 * Open the file of id and start a scan of it. The scan owns the
 * handle: rfilescan_close closes it.
 */
int rfilescan_open(rfile_registry_t *reg, int id, rfilescan_t *&out);

/*
 * Record mode: the next record: 0 with its bytes, length and hash, good until
 * the next call on the scan; 1 past the last.
 *
 * Errors: SM_ERR_INVALID (raw mode), SM_ERR_CORRUPT (a bad record
 * header, or a last record cut short), SM_ERR_IO (a read, or a file shorter
 * than it was written).
 */
int rfilescan_next(rfilescan_t *scan, const void *&record, uint32_t &len,
                   uint64_t &hval);

/*
 * Raw mode: give the bytes ahead of the scan, at least want of them
 * if the file has that many, in data, and how many in avail: fewer than
 * want means the end of the file. The bytes are good until the next call
 * on the scan, and a want over the read buffer grows it.
 *
 * Errors: SM_ERR_INVALID (record mode), SM_ERR_IO (a read, or a file
 * shorter than it was written).
 */
int rfilescan_peek(rfilescan_t *scan, size_t want, const void *&data,
                   size_t &avail);

/* Raw mode: step past the first n of the bytes peek gave. Not checked. */
void rfilescan_consume(rfilescan_t *scan, size_t n);

/* RAII for a scan: letting go of it ends it, as rfilescan_close(scan,
 * false) does. */
struct rfilescan_closer_t {
  void operator()(rfilescan_t *scan) const;
};
using rfilescan_ptr_t = std::unique_ptr<rfilescan_t, rfilescan_closer_t>;

/* Remember the place of the next record, or in raw mode the next byte. */
void rfilescan_mark(rfilescan_t *scan);

/* Go back to the remembered place, in either mode. */
int rfilescan_restore(rfilescan_t *scan);

/*
 * End a scan. One opened by rfilescan_open closes its handle, and with
 * dispose true deletes the file. One started on a handle is only
 * freed, and dispose has no meaning.
 */
int rfilescan_close(rfilescan_t *scan, bool dispose);

} // namespace sm0

#endif /* SM0_RFILE_H */
