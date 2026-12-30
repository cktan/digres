/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * rfile.cc -- row files (include/sm0_rfile.h, ../../RFILE.md). The
 * design and the code are those of hop's rfile.c and rfilereg.c (the
 * author's), on sm0's virtual files and error state. A registry is in
 * record mode or in raw mode; the buffers and the files are the same in
 * both, and only the calls that write and read differ.
 */
#include "sm0_rfile.h"

#include "sm0_error.h"
#include "sm_vfd.h"

#include <fcntl.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <memory>
#include <vector>

namespace sm0 {

namespace {

/* Registries made in this process: it names the files of each. */
std::atomic<uint64_t> registry_numbers{0};

/* Record mode: a record's header, before its bytes. A record is 8-aligned. */
constexpr uint16_t REC_MAGIC = 0x2024;
struct rec_header_t {
  uint16_t magic;
  uint8_t padding; /* the bytes after the record, to the next 8 */
  uint8_t unused;
  uint32_t len; /* the record's bytes, without header or padding */
  uint64_t hval;
};
static_assert(16 == sizeof(rec_header_t));

/* The bytes a record of len takes in a file. */
inline uint64_t record_size(uint32_t len) {
  return (sizeof(rec_header_t) + static_cast<uint64_t>(len) + 7) & ~7ull;
}

/* A buffer of bytes. */
struct bytes_t {
  std::unique_ptr<char[]> p;
  size_t cap = 0;

  /* Make the buffer cap bytes, keeping the first keep. */
  void grow(size_t new_cap, size_t keep) {
    std::unique_ptr<char[]> q(new char[new_cap]);
    if (keep > 0) {
      memcpy(q.get(), p.get(), keep);
    }
    p = std::move(q);
    cap = new_cap;
  }
};

} // namespace

/* A file of a registry: what outlives a handle. */
struct rfile_entry_t {
  std::string path;
  sm_vfd_t vfd = 0;
  uint64_t bytes = 0;   /* written to the file */
  uint64_t granted = 0; /* what the host's grow allowed, written or not */
  bool made = false;    /* the file is on disk */
  bool live = false;    /* the id is in use */
  bool open = false;    /* a handle holds it */
  /* A write failed, with this error: the file lost rows, and takes no more. */
  bool failed = false;
  errnum_t why = SM_OK;
  std::string why_msg;
};

struct rfile_registry_t : std::enable_shared_from_this<rfile_registry_t> {
  /* Delete every file, and close every fd: no handle is left, as each holds
   * the registry. */
  ~rfile_registry_t();

  rfile_options_t options;
  sm_vfd_cache_t *cache = nullptr; /* made with the first file */
  uint64_t number = 0;
  std::vector<rfile_entry_t> entries; /* entries[0] is not an id */
  int handles = 0;
};

struct rfile_t {
  rfile_registry_ptr_t hold; /* keeps the registry while the handle is open */
  rfile_registry_t *reg = nullptr;
  int id = 0;
  bool raw = false; /* the registry's mode, for the fast paths */
  bytes_t wbuf;
  size_t wtop = 0; /* the bytes in wbuf */
  std::vector<rfilescan_t *> scans;
};

struct rfilescan_t {
  rfile_t *file = nullptr;
  bool raw = false; /* the registry's mode, for the fast path */
  bool owns_file = false;
  bytes_t rbuf;
  size_t bot = 0, top = 0; /* rbuf[bot..top) is read from the file */
  uint64_t pos = 0;        /* the file offset of rbuf[0] */
  uint64_t mark = 0;       /* a remembered offset */
};

namespace {

/* The entry of a handle. */
inline rfile_entry_t &entry_of(const rfile_t *f) {
  return f->reg->entries[f->id];
}

/*
 * Make the file of an entry on disk, if it is not: the first call makes
 * the directory and the registry's cache. O_TRUNC, not O_EXCL: a file of
 * this name is one an earlier process of the same pid left, and no one
 * else's.
 */
int make_file(rfile_registry_t *reg, int id) {
  rfile_entry_t &e = reg->entries[id];
  if (e.made) {
    return 0;
  }
  if (nullptr == reg->cache) {
    std::error_code ec;
    // The directory is the caller's to name; the first file makes it.
    std::filesystem::create_directories(reg->options.dir, ec);
    if (ec) {
      return set_error(SM_ERR_IO, "rfile: cannot make {}: {}", reg->options.dir,
                       ec.message());
    }
    // One thread's cache, and a small share of real fds.
    reg->cache = sm_vfd_cache_make(reg->options.fd_share);
  }
  e.path = reg->options.dir + "/" + reg->options.prefix + "-" +
           std::to_string(getpid()) + "-" + std::to_string(reg->number) + "-" +
           std::to_string(id);
  e.vfd =
      sm_vfd_open(reg->cache, e.path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0600);
  if (e.vfd < 0) {
    e.vfd = 0;
    e.path.clear();
    return -1;
  }
  e.made = true;
  return 0;
}

/* Close the entry's fd and delete its file, and free its id. */
void drop_entry(rfile_registry_t *reg, int id) {
  rfile_entry_t &e = reg->entries[id];
  if (e.made) {
    sm_vfd_close(reg->cache, e.vfd);
    unlink(e.path.c_str());
    // The host's account of the file ends with it.
    if (nullptr != reg->options.gone) {
      // What the host granted: a write that failed leaves it more than the
      // file holds, and it must take back all.
      reg->options.gone(reg->options.hook_ctx, e.path.c_str(),
                        nullptr != reg->options.grow ? e.granted : e.bytes);
    }
  }
  e = rfile_entry_t{};
}

/* Write n bytes at the end of the entry's file, whole. */
int write_at_end(rfile_registry_t *reg, int id, const char *data, size_t n) {
  if (0 != make_file(reg, id)) {
    return -1;
  }
  rfile_entry_t &e = reg->entries[id];
  // The host may refuse the growth, for a limit on its temporary files.
  if (nullptr != reg->options.grow &&
      0 != reg->options.grow(reg->options.hook_ctx, n)) {
    return set_error(SM_ERR_DISKFULL, "rfile: the host refused {} bytes", n);
  }
  e.granted += n;
  while (n > 0) {
    struct iovec iov = {const_cast<char *>(data), n};
    ssize_t wrote =
        sm_vfd_writev(reg->cache, e.vfd, &iov, 1, static_cast<off_t>(e.bytes));
    if (wrote < 0) {
      return -1;
    }
    e.bytes += static_cast<uint64_t>(wrote);
    data += wrote;
    n -= static_cast<size_t>(wrote);
  }
  return 0;
}

/* 0 if every write of the file went well, else -1 with the error of the one
 * that failed. */
int check_whole(const rfile_t *f) {
  const rfile_entry_t &e = entry_of(f);
  return e.failed ? set_error(e.why, "{}", e.why_msg) : 0;
}

/*
 * Write n bytes at the end of the handle's file. A failure is the file's for
 * good: a part of the bytes may be in the file, and the rest are lost. The
 * buffer goes then, so that the next write finds no room, and comes to
 * check_whole(): the usual write has no test for it.
 */
int write_out(rfile_t *f, const char *data, size_t n) {
  if (0 == write_at_end(f->reg, f->id, data, n)) {
    return 0;
  }
  f->wbuf = bytes_t{};
  f->wtop = 0;
  rfile_entry_t &e = entry_of(f);
  e.failed = true;
  e.why = errnum();
  e.why_msg = errmsg();
  return -1;
}

/* Write the handle's buffer. */
int flush_buffer(rfile_t *f) {
  if (0 != check_whole(f)) {
    return -1;
  }
  if (0 == f->wtop) {
    return 0;
  }
  if (0 != write_out(f, f->wbuf.p.get(), f->wtop)) {
    return -1;
  }
  f->wtop = 0;
  return 0;
}

/* Make room for n more bytes in the write buffer. */
int ensure_write(rfile_t *f, size_t n) {
  if (nullptr == f->wbuf.p) {
    // A handle on a file that failed has no buffer, and gets none.
    if (0 != check_whole(f)) {
      return -1;
    }
    f->wbuf.grow(std::max<size_t>(f->reg->options.buffer_bytes, n), 0);
  }
  if (f->wbuf.cap - f->wtop >= n) {
    return 0;
  }
  if (0 != flush_buffer(f)) {
    return -1;
  }
  if (f->wbuf.cap < n) {
    // A record bigger than the buffer: a buffer that fits it.
    f->wbuf.grow(n + n / 4, 0);
  }
  return 0;
}

/*
 * Read more of the file into the scan's buffer, after what it holds.
 * What the writer has in its buffer is read from there. Adds nothing at
 * the end of the file. Returns 0, or -1.
 */
int read_more(rfilescan_t *s) {
  rfile_t *f = s->file;
  rfile_registry_t *reg = f->reg;
  rfile_entry_t &e = entry_of(f);
  // Move what is left to the front.
  if (s->bot > 0) {
    memmove(s->rbuf.p.get(), s->rbuf.p.get() + s->bot, s->top - s->bot);
    s->pos += s->bot;
    s->top -= s->bot;
    s->bot = 0;
  }
  const uint64_t logical_end = e.bytes + f->wtop;
  const uint64_t next = s->pos + s->top;
  if (next >= logical_end) {
    return 0;
  }
  if (nullptr == s->rbuf.p) {
    s->rbuf.grow(reg->options.buffer_bytes, 0);
  } else if (s->rbuf.cap == s->top) {
    // A record is bigger than the buffer: grow it.
    if (s->rbuf.cap >= (1ull << 31)) {
      return set_error(SM_ERR_CORRUPT, "rfile: a record is too big");
    }
    s->rbuf.grow(s->rbuf.cap + s->rbuf.cap / 2 + 1024, s->top);
  }
  size_t n = std::min<uint64_t>(s->rbuf.cap - s->top, logical_end - next);
  if (next >= e.bytes) {
    memcpy(s->rbuf.p.get() + s->top, f->wbuf.p.get() + (next - e.bytes), n);
    s->top += n;
    return 0;
  }
  n = std::min<uint64_t>(n, e.bytes - next);
  struct iovec iov = {s->rbuf.p.get() + s->top, n};
  ssize_t got =
      sm_vfd_readv(reg->cache, e.vfd, &iov, 1, static_cast<off_t>(next));
  if (got < 0) {
    return -1;
  }
  if (0 == got) {
    return set_error(SM_ERR_IO,
                     "rfile {}: the file is shorter than "
                     "its {} bytes",
                     e.path, e.bytes);
  }
  s->top += static_cast<size_t>(got);
  // The next buffer's worth, while the caller works through this one.
  sm_vfd_prefetch(reg->cache, e.vfd, static_cast<off_t>(next + got),
                  static_cast<off_t>(reg->options.buffer_bytes));
  return 0;
}

/* Free a scan, and take it off its handle. */
void free_scan(rfilescan_t *s) {
  auto &v = s->file->scans;
  v.erase(std::remove(v.begin(), v.end(), s), v.end());
  delete s;
}

} // namespace

int rfile_registry_open(const rfile_options_t &options,
                        rfile_registry_ptr_t &out) {
  if (options.dir.empty() || options.fd_share < 1 ||
      0 == options.buffer_bytes) {
    return set_error(SM_ERR_INVALID, "rfile: a registry needs a directory, "
                                     "a buffer and a share of fds");
  }
  auto reg = std::make_shared<rfile_registry_t>();
  reg->options = options;
  reg->number = registry_numbers.fetch_add(1);
  reg->entries.emplace_back(); /* id 0 is no file */
  out = std::move(reg);
  return 0;
}

rfile_registry_t::~rfile_registry_t() {
  for (size_t id = 1; id < entries.size(); id++) {
    drop_entry(this, static_cast<int>(id));
  }
  // The cache closes whatever fds are left.
  if (nullptr != cache) {
    sm_vfd_cache_free(cache);
  }
}

void rfile_registry_release_fds(rfile_registry_t *reg) {
  if (nullptr != reg->cache) {
    sm_vfd_close_all(reg->cache);
  }
}

rfile_registry_ptr_t rfile_registry_ref(rfile_registry_t *reg) {
  return reg->shared_from_this();
}

const std::string &rfile_registry_dir(const rfile_registry_t *reg) {
  return reg->options.dir;
}

int rfile_new(rfile_registry_t *reg, int &id) {
  reg->entries.emplace_back();
  reg->entries.back().live = true;
  id = static_cast<int>(reg->entries.size()) - 1;
  return 0;
}

void rfile_drop(rfile_registry_t *reg, int id) {
  if (1 <= id && static_cast<size_t>(id) < reg->entries.size() &&
      !reg->entries[id].open) {
    drop_entry(reg, id);
  }
}

uint64_t rfile_bytes(const rfile_registry_t *reg, int id) {
  return reg->entries[id].bytes;
}

int rfile_open(rfile_registry_t *reg, int id, rfile_t *&out) {
  if (id < 1 || static_cast<size_t>(id) >= reg->entries.size() ||
      !reg->entries[id].live) {
    return set_error(SM_ERR_INVALID, "rfile: no file {}", id);
  }
  auto *f = new rfile_t;
  f->hold = reg->shared_from_this();
  f->reg = reg;
  f->id = id;
  f->raw = reg->options.raw;
  reg->entries[id].open = true;
  reg->handles++;
  out = f;
  return 0;
}

int rfile_id(const rfile_t *file) { return file->id; }

int rfile_emplace(rfile_t *file, uint32_t len, uint64_t hval, void *&dest) {
  if (file->reg->options.raw) {
    return set_error(SM_ERR_INVALID, "rfile: a raw registry has no records");
  }
  if (0 == len || len > RFILE_MAX_RECORD) {
    return set_error(SM_ERR_INVALID, "rfile: a record of {} bytes", len);
  }
  const uint64_t size = record_size(len);
  if (0 != ensure_write(file, size)) {
    return -1;
  }
  char *at = file->wbuf.p.get() + file->wtop;
  auto *h = reinterpret_cast<rec_header_t *>(at);
  h->magic = REC_MAGIC;
  h->padding = static_cast<uint8_t>(size - sizeof(*h) - len);
  h->unused = 0;
  h->len = len;
  h->hval = hval;
  // The padding is zero, so the file is the same bytes every run.
  memset(at + sizeof(*h) + len, 0, h->padding);
  file->wtop += size;
  dest = at + sizeof(*h);
  return 0;
}

int rfile_put(rfile_t *file, std::string_view record, uint64_t hval) {
  void *dest = nullptr;
  if (record.size() > RFILE_MAX_RECORD) {
    return set_error(SM_ERR_INVALID, "rfile: a record of {} bytes",
                     record.size());
  }
  if (0 !=
      rfile_emplace(file, static_cast<uint32_t>(record.size()), hval, dest)) {
    return -1;
  }
  memcpy(dest, record.data(), record.size());
  return 0;
}

namespace {

/*
 * The write that is not the usual one: a registry in record mode, a
 * buffer to make or to flush, a write over the buffer, or one of no bytes.
 * It is a function of its own so that the usual write is a leaf, with no frame.
 */
__attribute__((noinline)) int write_slow(rfile_t *file, const void *data,
                                         size_t n) {
  if (!file->raw) {
    return set_error(SM_ERR_INVALID, "rfile: only a raw registry writes bytes");
  }
  if (0 == n) {
    // Nothing to add, but a write that failed before is still an error.
    return check_whole(file);
  }
  if (n > file->reg->options.buffer_bytes) {
    // Over the buffer: out as it is, after what the buffer holds.
    return 0 != flush_buffer(file)
               ? -1
               : write_out(file, static_cast<const char *>(data), n);
  }
  if (0 != ensure_write(file, n)) {
    return -1;
  }
  memcpy(file->wbuf.p.get() + file->wtop, data, n);
  file->wtop += n;
  return 0;
}

} // namespace

int rfile_write(rfile_t *file, const void *data, size_t n) {
  // The usual write: raw mode, and it fits the buffer. No bytes, n - 1 the most
  // a size_t holds, never do: they go the slow way, with no test here for them.
  if (__builtin_expect(file->raw && n - 1 < file->wbuf.cap - file->wtop, 1)) {
    memcpy(file->wbuf.p.get() + file->wtop, data, n);
    file->wtop += n;
    return 0;
  }
  return write_slow(file, data, n);
}

int rfile_flush(rfile_t *file) { return flush_buffer(file); }

int rfile_close(rfile_t *file, bool dispose) {
  if (nullptr == file) {
    return 0;
  }
  // The handle held the registry: keep it until the file is dropped.
  rfile_registry_ptr_t hold = file->hold;
  rfile_registry_t *reg = file->reg;
  const int id = file->id;
  int rc = 0;
  if (!dispose) {
    rc = flush_buffer(file);
  }
  while (!file->scans.empty()) {
    free_scan(file->scans.back());
  }
  reg->entries[id].open = false;
  reg->handles--;
  delete file;
  if (dispose) {
    drop_entry(reg, id);
  }
  return rc;
}

int rfilescan_start(rfile_t *file, rfilescan_t *&out) {
  auto s = std::make_unique<rfilescan_t>();
  s->file = file;
  s->raw = file->raw;
  file->scans.push_back(s.get());
  out = s.release();
  return 0;
}

int rfilescan_open(rfile_registry_t *reg, int id, rfilescan_t *&out) {
  rfile_t *f = nullptr;
  if (0 != rfile_open(reg, id, f)) {
    return -1;
  }
  // The handle closes if the scan cannot be made: it holds the registry.
  rfile_ptr_t hold(f);
  rfilescan_t *s = nullptr;
  rfilescan_start(f, s);
  s->owns_file = true;
  hold.release();
  out = s;
  return 0;
}

int rfilescan_next(rfilescan_t *scan, const void *&record, uint32_t &len,
                   uint64_t &hval) {
  if (scan->file->reg->options.raw) {
    return set_error(SM_ERR_INVALID, "rfile: a raw registry has no records");
  }
  for (;;) {
    const size_t inuse = scan->top - scan->bot;
    if (inuse >= sizeof(rec_header_t)) {
      auto *h = reinterpret_cast<const rec_header_t *>(scan->rbuf.p.get() +
                                                       scan->bot);
      if (REC_MAGIC != h->magic) {
        return set_error(SM_ERR_CORRUPT, "rfile: a record has a bad magic");
      }
      const uint64_t size = record_size(h->len);
      if (0 == h->len || h->len > RFILE_MAX_RECORD ||
          sizeof(*h) + h->len + h->padding != size) {
        return set_error(SM_ERR_CORRUPT, "rfile: a record has a bad length");
      }
      if (inuse >= size) {
        record = reinterpret_cast<const char *>(h) + sizeof(*h);
        len = h->len;
        hval = h->hval;
        scan->bot += size;
        return 0;
      }
    }
    if (0 != read_more(scan)) {
      return -1;
    }
    if (scan->top - scan->bot == inuse) {
      // Nothing was added: the end of the file.
      if (0 == inuse) {
        return 1;
      }
      return set_error(SM_ERR_CORRUPT, "rfile: the last record is cut short");
    }
  }
}

namespace {

/*
 * The peek that is not the usual one: a registry in record mode, or
 * bytes to read. It is a function of its own so that the usual peek is
 * a leaf, with no frame.
 */
__attribute__((noinline)) int peek_slow(rfilescan_t *scan, size_t want,
                                        const void *&data, size_t &avail) {
  if (!scan->raw) {
    return set_error(SM_ERR_INVALID, "rfile: only a raw registry peeks");
  }
  for (;;) {
    const size_t inuse = scan->top - scan->bot;
    if (inuse >= want) {
      break;
    }
    if (0 != read_more(scan)) {
      return -1;
    }
    if (scan->top - scan->bot == inuse) {
      // Nothing was added: the end of the file.
      break;
    }
  }
  data = nullptr == scan->rbuf.p ? nullptr : scan->rbuf.p.get() + scan->bot;
  avail = scan->top - scan->bot;
  return 0;
}

} // namespace

int rfilescan_peek(rfilescan_t *scan, size_t want, const void *&data,
                   size_t &avail) {
  // The usual peek: raw mode, and the buffer holds enough.
  if (__builtin_expect(scan->raw && scan->top - scan->bot >= want, 1)) {
    data = scan->rbuf.p.get() + scan->bot;
    avail = scan->top - scan->bot;
    return 0;
  }
  return peek_slow(scan, want, data, avail);
}

void rfilescan_consume(rfilescan_t *scan, size_t n) { scan->bot += n; }

void rfilescan_mark(rfilescan_t *scan) { scan->mark = scan->pos + scan->bot; }

int rfilescan_restore(rfilescan_t *scan) {
  const uint64_t lo = scan->pos;
  const uint64_t hi = scan->pos + scan->top;
  if (scan->mark < lo || scan->mark >= hi) {
    // Out of the buffer: read again from there.
    scan->pos = scan->mark;
    scan->bot = scan->top = 0;
    return 0;
  }
  scan->bot = scan->mark - scan->pos;
  return 0;
}

void rfile_closer_t::operator()(rfile_t *file) const {
  rfile_close(file, false);
}

void rfilescan_closer_t::operator()(rfilescan_t *scan) const {
  rfilescan_close(scan, false);
}

int rfilescan_close(rfilescan_t *scan, bool dispose) {
  if (nullptr == scan) {
    return 0;
  }
  if (!scan->owns_file) {
    free_scan(scan);
    return 0;
  }
  return rfile_close(scan->file, dispose);
}

} // namespace sm0
