/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * fileset.cc -- file sets (../COLSTORE.md §4.5, §13): groups of
 * immutable files, named by a versioned key of class 0x05 in a
 * store. sm1 writes the files and makes them durable, puts and
 * erases the key in a transaction, unlinks the files of an abort,
 * deletes them in GC once no snapshot can see them, and settles at
 * open the pending keys a crash left: a pending key, of class 0x06,
 * names a file set whose files may exist before its key commits.
 *
 * A file set is named by a row group's id and its version,
 * (rg_id, ver). Its files are under the store's RocksDB directory:
 *
 *   colstore/<storeid>/<rg_id % 64>/<rg_id / 16384>/<rg_id>.<ver>.<name>
 *
 * The first level spreads consecutive row groups over 64
 * directories; the second grows with the table, so no directory
 * passes 16384 / 64 row groups. A file never moves.
 */

#include "error.h"
#include "log.h"
#include "session.h"
#include "sm0_codec.h"
#include "sm0_defer.h"
#include "version.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <tuple>

using namespace sm1_internal;

namespace fs = std::filesystem;

namespace {

/*
 * The directories of a store's file sets (../COLSTORE.md §4.1): a
 * row group's are in rg_id % spread_dirs, then rg_id / range_rgs.
 */
constexpr uint64_t spread_dirs = 64;
constexpr uint64_t range_rgs = 16384;

/* The length of a file set's userkey: be64(rg_id), then ver's byte. */
constexpr size_t userkey_len = 9;

/* The userkey of file set (rg_id, ver). */
std::string fs_userkey(uint64_t rg_id, uint32_t ver) {
  std::string k;
  sm0::put_be64(k, rg_id);
  k.push_back(static_cast<char>(ver));
  return k;
}

/* Fail with SM_ERR_INVALID if ver is past a row group's last version. */
int check_ver(uint32_t ver) {
  return ver <= sm1::fileset_last_ver
             ? 0
             : set_error(sm1::SM_ERR_INVALID, "file set version {} past {}",
                         ver, sm1::fileset_last_ver);
}

/* The prefix of every file name of file set (rg_id, ver). */
std::string file_prefix(uint64_t rg_id, uint32_t ver) {
  return std::to_string(rg_id) + "." + std::to_string(ver) + ".";
}

/* The directory of store storeid's file sets, in the instance rdb. */
fs::path store_dir(const rocksdb::DB *rdb, uint64_t storeid) {
  return fs::path(rdb->GetName()) / "colstore" / std::to_string(storeid);
}

/* The directory of row group rg_id's file sets. */
fs::path set_dir(const rocksdb::DB *rdb, uint64_t storeid, uint64_t rg_id) {
  return store_dir(rdb, storeid) / std::to_string(rg_id % spread_dirs) /
         std::to_string(rg_id / range_rgs);
}

/* A name of a file set's file: letters, digits, '.' and '_'. */
int check_name(std::string_view name) {
  if (name.empty() || name.size() > 64) {
    return set_error(sm1::SM_ERR_INVALID, "file set file name of {} bytes",
                     name.size());
  }
  for (char c : name) {
    if (!isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_') {
      return set_error(sm1::SM_ERR_INVALID, "bad file set file name");
    }
  }
  return 0;
}

/* Write all of data to fd at its offset; false on a failure. */
bool write_all(int fd, const char *p, size_t n) {
  while (n > 0) {
    ssize_t w = ::write(fd, p, n);
    if (w < 0) {
      if (errno == EINTR) {
        continue;
      }
      return false;
    }
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

/* Make dir durable: fsync it, so a file made in it stays. */
int sync_dir(db_t *db, const fs::path &dir) {
  if (db->test_on_dir_sync) {
    db->test_on_dir_sync(dir.string());
  }
  int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    return set_errno_error(errno, "open a file set directory");
  }
  int r = ::fsync(fd);
  int e = errno;
  ::close(fd);
  return r == 0 ? 0 : set_errno_error(e, "fsync a file set directory");
}

/*
 * Make dir's entry durable in its parent, and each parent's in its
 * own, up to the database's directory, four levels up: once for
 * each, as db->fs_dirs records. Returns 0 or -1.
 * 1. Walk up from dir while a directory is not in fs_dirs.
 * 2. From the top down, sync each one's parent, then record it: a
 *    recorded directory has every one above it durable too.
 * Two sessions may sync one directory at once; neither records it
 * before its own sync.
 */
int sync_new_dirs(db_t *db, const fs::path &dir) {
  fs::path chain[4];
  int n = 0;
  {
    std::lock_guard<std::mutex> guard(db->fs_dirs_mu);
    for (fs::path p = dir; n < 4 && !db->fs_dirs.contains(p.string());
         p = p.parent_path()) {
      chain[n++] = p;
    }
  }
  for (int i = n - 1; i >= 0; i--) {
    if (sync_dir(db, chain[i].parent_path()) != 0) {
      return -1;
    }
    std::lock_guard<std::mutex> guard(db->fs_dirs_mu);
    db->fs_dirs.insert(chain[i].string());
  }
  return 0;
}

/* Whether the transaction made a file of set (rg_id, ver) of storeid. */
bool made_files(const sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                uint32_t ver) {
  // A set's files are made one after another: look from the newest.
  for (auto it = s->fs_pending.rbegin(); it != s->fs_pending.rend(); ++it) {
    if (it->storeid == storeid && it->rg_id == rg_id && it->ver == ver) {
      return true;
    }
  }
  return false;
}

/* The key of pending file set (rg_id, ver): its class, then its userkey. */
std::string pending_key(uint64_t rg_id, uint32_t ver) {
  return std::string(1, key_class_pending) + fs_userkey(rg_id, ver);
}

/*
 * Put the pending key of file set (rg_id, ver) of store st, before its
 * first file is made (../COLSTORE.md §13), and list it in the
 * transaction. A temporary store's set is listed with no key, as a
 * crash takes its instance: a commit still unlinks it if no put names
 * it. It bars a prepare from here, as the put may never come. A set is listed
 * once, at its first file: listed again past a savepoint, a rollback to it
 * would erase the key of the set's files from before it. Returns 0 or -1.
 */
int pending_put(sm1::session_t *s, const store_t &st, uint64_t storeid,
                uint64_t rg_id, uint32_t ver) {
  if (made_files(s, storeid, rg_id, ver)) {
    return 0;
  }
  if (st.owner) {
    s->temp_touched = true;
    s->fs_pending.push_back({storeid, rg_id, ver});
    return 0;
  }
  // The key names its writer.
  if (s->xid == 0 && xct_alloc_xid(s) != 0) {
    return -1;
  }
  std::string val;
  sm0::put_be64(val, s->xid);
  rocksdb::WriteOptions wo;
  // Synced: the key must outlive any crash the files outlive.
  wo.sync = true;
  rocksdb::Status status = st.rdb->Put(wo, st.cf, pending_key(rg_id, ver), val);
  if (!status.ok()) {
    return set_status_error(status, "write a pending file set key");
  }
  s->fs_pending.push_back({storeid, rg_id, ver});
  return 0;
}

/*
 * Erase the pending keys of list, from its from'th on, by one write; a
 * temporary store's set has none. Unsynced: a key a crash brings back is
 * settled at the next open. A failure is logged, for the same reason.
 */
void pending_erase(db_t *db,
                   const std::vector<sm1::session_t::fs_pending_t> &list,
                   size_t from) noexcept {
  // Each store's handle stays until the write.
  std::map<uint64_t, store_t> stores;
  rocksdb::WriteBatch batch;
  for (size_t i = from; i < list.size(); i++) {
    const sm1::session_t::fs_pending_t &p = list[i];
    auto [it, added] = stores.try_emplace(p.storeid);
    if (added) {
      it->second = db_store(db, p.storeid);
    }
    const store_t &st = it->second;
    if (!st.cf || st.owner) {
      continue; // its store's CF is gone, and the key with it; or no key
    }
    batch.Delete(st.cf, pending_key(p.rg_id, p.ver));
  }
  if (0 == batch.Count()) {
    return;
  }
  if (db->test_before_pending_erase) {
    db->test_before_pending_erase();
  }
  rocksdb::Status status = db->rdb->Write(rocksdb::WriteOptions(), &batch);
  if (!status.ok()) {
    log_msg(sm1::loglevel_t::warn,
            "database {}: erasing the pending keys of {} file sets failed: "
            "{}; the next open erases them",
            db->name.c_str(), batch.Count(), status.ToString().c_str());
  }
}

/*
 * Whether the files of file set (rg_id, ver) of store st stay at open:
 * the newest version of its key whose writer committed or is prepared
 * is a put. A version that cannot be judged keeps them.
 */
bool set_kept(db_t *db, const store_t &st, uint64_t rg_id, uint32_t ver) {
  std::string uk = fs_userkey(rg_id, ver);
  rocksdb::ReadOptions ro;
  ro.prefix_same_as_start = true;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  for (it->Seek(version_bound(uk, '\x00', key_class_fileset)); it->Valid();
       it->Next()) {
    version_t v;
    version_decode_key(it->key(), &v);
    if (it->key()[0] != key_class_fileset || v.userkey != uk) {
      break;
    }
    if (!version_decode_value(it->value(), &v)) {
      return true;
    }
    uint64_t ts;
    xct_state_t state = (v.flags & version_stamped)
                            ? XCT_COMMITTED
                            : xct_status(db, v.xid, &ts);
    if (state == XCT_DEAD) {
      continue;
    }
    if (state == XCT_COMMITTED) {
      return !(v.flags & version_tombstone);
    }
    return true; // prepared, or not judged
  }
  return !it->status().ok();
}

} // namespace

namespace sm1_internal {

/* Unlink every file of file set (rg_id, ver); see session.h. */
bool fileset_unlink(const rocksdb::DB *rdb, uint64_t storeid, uint64_t rg_id,
                    uint32_t ver) {
  std::error_code ec;
  fs::path dir = set_dir(rdb, storeid, rg_id);
  std::string prefix = file_prefix(rg_id, ver);
  fs::directory_iterator it(dir, ec);
  // No directory: no file of the set was made.
  if (ec) {
    return ec == std::errc::no_such_file_or_directory;
  }
  bool ok = true;
  // increment(), as ++ throws, and a commit calls this.
  for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
    const fs::directory_entry &e = *it;
    std::string n = e.path().filename().string();
    if (n.compare(0, prefix.size(), prefix) == 0) {
      std::error_code rc;
      fs::remove(e.path(), rc);
      ok = ok && !rc;
    }
  }
  return ok && !ec;
}

/* The file set a userkey names; see session.h. */
bool fileset_userkey_decode(std::string_view uk, uint64_t &rg_id,
                            uint32_t &ver) {
  if (uk.size() != userkey_len) {
    return false;
  }
  rg_id = sm0::get_be64(uk.data());
  ver = static_cast<uint8_t>(uk[8]);
  return true;
}

/* Remove the directory of a store's file sets; see session.h. */
void fileset_drop_store(db_t *db, const rocksdb::DB *rdb, uint64_t storeid) {
  const fs::path dir = store_dir(rdb, storeid);
  std::error_code ec;
  fs::remove_all(dir, ec);
  // Forget its directories, or the cache grows with every store made.
  // The separator keeps store 1 apart from store 10.
  const std::string top = dir.string(), under = top + '/';
  std::lock_guard<std::mutex> guard(db->fs_dirs_mu);
  std::erase_if(db->fs_dirs, [&](const std::string &d) {
    return d == top || d.starts_with(under);
  });
}

/* Unlink a transaction's files, and erase its pending keys; see session.h. */
void fileset_discard(sm1::session_t *s, size_t files, size_t pending) {
  bool ok = true;
  for (size_t i = files; i < s->fs_files.size(); i++) {
    std::error_code ec;
    fs::remove(s->fs_files[i], ec);
    ok = ok && !ec;
  }
  s->fs_files.resize(std::min(files, s->fs_files.size()));
  // A prepared transaction has no list of files: its file sets go
  // whole.
  if (s->prepared) {
    for (size_t i = pending; i < s->fs_pending.size(); i++) {
      const sm1::session_t::fs_pending_t &p = s->fs_pending[i];
      store_t st = db_store(s->db, p.storeid);
      if (st.cf && !fileset_unlink(st.rdb, p.storeid, p.rg_id, p.ver)) {
        ok = false;
      }
    }
  }
  // A file left behind keeps the keys, so the next open unlinks it.
  if (ok) {
    pending_erase(s->db, s->fs_pending, pending);
  } else {
    log_msg(sm1::loglevel_t::warn,
            "database {}: a file set file could not be unlinked; the next "
            "open unlinks it",
            s->db->name.c_str());
  }
  s->fs_pending.resize(std::min(pending, s->fs_pending.size()));
}

/* Close the files appended to after the first n; see session.h. */
void fileset_close_appends(sm1::session_t *s, size_t n) noexcept {
  for (size_t i = n; i < s->fs_appends.size(); i++) {
    if (s->fs_appends[i].fd >= 0) {
      ::close(s->fs_appends[i].fd);
    }
  }
  s->fs_appends.resize(std::min(n, s->fs_appends.size()));
}

/*
 * Erase the committed transaction's pending keys; see session.h. A set
 * whose key it did not put keeps its key while a file of it could not
 * be unlinked, so the next open unlinks it.
 */
void fileset_committed(sm1::session_t *s) noexcept {
  std::vector<sm1::session_t::fs_pending_t> settled;
  // Sorted, as a large load has many, and the locks are held.
  std::vector<std::tuple<uint64_t, uint64_t, uint32_t>> puts;
  puts.reserve(s->fs_puts.size());
  for (const sm1::session_t::fs_pending_t &q : s->fs_puts) {
    puts.emplace_back(q.storeid, q.rg_id, q.ver);
  }
  std::sort(puts.begin(), puts.end());
  for (const sm1::session_t::fs_pending_t &p : s->fs_pending) {
    if (!std::binary_search(puts.begin(), puts.end(),
                            std::make_tuple(p.storeid, p.rg_id, p.ver))) {
      store_t st = db_store(s->db, p.storeid);
      if (st.cf && !fileset_unlink(st.rdb, p.storeid, p.rg_id, p.ver)) {
        log_msg(sm1::loglevel_t::warn,
                "database {}: unlinking file set ({}, {}) of store {}, "
                "never put, failed; the next open unlinks it",
                s->db->name.c_str(), p.rg_id, p.ver, p.storeid);
        continue;
      }
    }
    settled.push_back(p);
  }
  pending_erase(s->db, settled, 0);
  s->fs_pending.clear();
  s->fs_puts.clear();
}

/*
 * Settle the file sets a crash may have left (../COLSTORE.md §13), at
 * open, after recovery restored the prepared transactions. It lists
 * colstore/, one directory for each store, and no file set's
 * directory.
 * 1. For each store directory: if the store is gone, remove the
 *    directory, as its drop did not finish.
 * 2. For each pending key of the store: if its writer is prepared
 *    and put the set's key, hand it to the prepared transaction,
 *    whose fate settles it.
 * 3. Else, if no committed put of its file set's key keeps the files,
 *    unlink them.
 * 4. Erase the pending key, unless a file could not be unlinked.
 */
void fileset_recover(db_t *db) {
  std::error_code ec;
  fs::path root = fs::path(db->rdb->GetName()) / "colstore";
  if (!fs::exists(root, ec)) {
    return;
  }
  // The prepared transactions, by xid.
  std::unordered_map<uint64_t, sm1::session_t *> prepared;
  {
    // Hold prepared_mu while reading the registry.
    std::lock_guard<std::mutex> guard(db->prepared_mu);
    for (const auto &[gid, entry] : db->prepared) {
      if (entry.g) {
        prepared[entry.xid] = entry.g;
      }
    }
  }
  for (fs::directory_iterator dirs(root, ec);
       !ec && dirs != fs::directory_iterator(); dirs.increment(ec)) {
    const fs::directory_entry &sd = *dirs;
    uint64_t storeid = strtoull(sd.path().filename().c_str(), nullptr, 10);
    store_t st = db_store(db, storeid);
    // 1. A store that is gone: its directory goes with it.
    if (!st.cf) {
      fs::remove_all(sd.path(), ec);
      continue;
    }
    rocksdb::ReadOptions ro;
    ro.total_order_seek = true;
    std::string lo(1, key_class_pending), hi(1, key_class_pending + 1);
    rocksdb::Slice upper(hi);
    ro.iterate_upper_bound = &upper;
    std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
    rocksdb::WriteBatch erase;
    for (it->Seek(lo); it->Valid(); it->Next()) {
      rocksdb::Slice k = it->key();
      rocksdb::Slice v = it->value();
      uint64_t rg_id;
      uint32_t ver;
      if (!fileset_userkey_decode({k.data() + 1, k.size() - 1}, rg_id, ver) ||
          v.size() != 8) {
        continue; // not one: left alone
      }
      // 2. A prepared writer's, whose put keeps the files; a set it
      //    never put goes now, as it can put none from here.
      bool kept = set_kept(db, st, rg_id, ver);
      auto g = prepared.find(sm0::get_be64(v.data()));
      if (g != prepared.end() && kept) {
        g->second->fs_pending.push_back({storeid, rg_id, ver});
        g->second->fs_puts.push_back({storeid, rg_id, ver});
        continue;
      }
      // 3. Its files, unless a committed put keeps them.
      if (!kept && !fileset_unlink(st.rdb, storeid, rg_id, ver)) {
        log_msg(sm1::loglevel_t::warn,
                "database {}: unlinking file set ({}, {}) of store {} "
                "failed; the next open tries again",
                db->name.c_str(), rg_id, ver, storeid);
        continue;
      }
      // 4. Settled.
      erase.Delete(st.cf, k);
    }
    rocksdb::Status status = it->status();
    if (status.ok() && erase.Count() > 0) {
      status = st.rdb->Write(store_write_options(st), &erase);
    }
    if (!status.ok()) {
      log_msg(sm1::loglevel_t::warn,
              "database {}: settling the pending file sets of store {} "
              "failed: {}; the next open tries again",
              db->name.c_str(), storeid, status.ToString().c_str());
    }
  }
}

} // namespace sm1_internal

namespace {

/*
 * Create file name of file set (rg_id, ver) of store storeid, for the
 * session's transaction to write, into fd, its directory into dir.
 * Returns 0 or -1.
 * 1. Check the transaction, the version, the name and the store.
 * 2. Make the set's directories; sync each one not known durable in
 *    its parent, up to the database's directory, so the open finds
 *    the store's directory for its pending keys. A temporary store
 *    syncs none: a crash takes its instance.
 * 3. Record the set as pending, before its first file exists.
 * 4. Create the file, never over one that exists, and list it, so an
 *    abort unlinks it whatever happens next.
 */
int make_file(sm1::session_t *s, uint64_t storeid, uint64_t rg_id, uint32_t ver,
              std::string_view name, fs::path &dir, int &fd) {
  // 1. The checks.
  if (xct_check_active(s) != 0 || check_ver(ver) != 0 ||
      check_name(name) != 0) {
    return -1;
  }
  const store_t &st = session_store(s, storeid);
  if (!st.cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  if (!st.owner && xct_check_readonly(s) != 0) {
    return -1;
  }
  // 2. The directories.
  dir = set_dir(st.rdb, storeid, rg_id);
  std::error_code ec;
  fs::create_directories(dir, ec);
  if (ec) {
    return set_errno_error(ec.value(), "make a file set directory");
  }
  if (!st.owner && sync_new_dirs(s->db, dir) != 0) {
    return -1;
  }
  // 3. Pending.
  if (pending_put(s, st, storeid, rg_id, ver) != 0) {
    return -1;
  }
  // 4. The file.
  fs::path path = dir / (file_prefix(rg_id, ver) + std::string(name));
  fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0) {
    return set_errno_error(errno, "create a file set file");
  }
  s->fs_files.push_back(path.string());
  return 0;
}

/*
 * Make the files of file set (rg_id, ver) of store storeid durable
 * before the set's key is put: the key names them. Returns 0 or -1.
 * 1. Sync and close each file the transaction appended to.
 * 2. If the transaction made a file of the set, sync the set's
 *    directory once, for the names of every file it made.
 * A temporary store syncs nothing: a crash takes its instance.
 */
int appends_close(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                  uint32_t ver) {
  const store_t &st = session_store(s, storeid);
  const bool temp = nullptr != st.owner;
  for (sm1::session_t::fs_append_t &a : s->fs_appends) {
    if (a.storeid != storeid || a.rg_id != rg_id || a.ver != ver || a.fd < 0) {
      continue;
    }
    bool ok = temp || 0 == ::fdatasync(a.fd);
    int e = errno;
    ::close(a.fd);
    a.fd = -1;
    if (!ok) {
      return set_errno_error(e, "sync a file set file");
    }
  }
  if (!st.cf || temp || !made_files(s, storeid, rg_id, ver)) {
    return 0;
  }
  return sync_dir(s->db, set_dir(st.rdb, storeid, rg_id));
}

} // namespace

/* Write one file of a file set, durably; see sm1.h. */
int sm1::fileset_write(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                       uint32_t ver, std::string_view name,
                       std::string_view bytes) {
  fs::path dir;
  int fd = -1;
  if (make_file(s, storeid, rg_id, ver, name, dir, fd) != 0) {
    return -1;
  }
  // A temporary store's file needs no sync: a crash takes its instance.
  const bool temp = nullptr != session_store(s, storeid).owner;
  bool ok = write_all(fd, bytes.data(), bytes.size()) &&
            (temp || 0 == ::fdatasync(fd));
  int e = errno;
  ::close(fd);
  if (!ok) {
    return set_errno_error(e, "write a file set file");
  }
  // The file's name is synced by the set's put, which names it.
  return 0;
}

/*
 * Append to one file of a file set; see sm1.h.
 * 1. Find the file among those the transaction appended to: one closed
 *    by its set's put takes no more.
 * 2. Else make it, which refuses a file that exists, and list it open.
 * 3. Append the bytes, unsynced: the set's put syncs them.
 */
int sm1::fileset_append(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                        uint32_t ver, std::string_view name,
                        std::string_view bytes) {
  // 1. Appended to before.
  sm1::session_t::fs_append_t *a = nullptr;
  for (sm1::session_t::fs_append_t &e : s->fs_appends) {
    if (e.storeid == storeid && e.rg_id == rg_id && e.ver == ver &&
        e.name == name) {
      a = &e;
      break;
    }
  }
  if (a && a->fd < 0) {
    return set_error(sm1::SM_ERR_INVALID,
                     "file set ({}, {}) file {} was put, and takes no more",
                     rg_id, ver, std::string(name));
  }
  if (a && xct_check_active(s) != 0) {
    return -1;
  }
  // 2. A new file.
  if (!a) {
    fs::path dir;
    int fd = -1;
    if (make_file(s, storeid, rg_id, ver, name, dir, fd) != 0) {
      if (sm1::SM_ERR_EXISTS == errnum()) {
        return set_error(sm1::SM_ERR_INVALID,
                         "file set ({}, {}) file {} exists: only a file "
                         "fileset_append made takes an append",
                         rg_id, ver, std::string(name));
      }
      return -1;
    }
    s->fs_appends.push_back({storeid, rg_id, ver, std::string(name), fd});
    a = &s->fs_appends.back();
  }
  // 3. The bytes.
  if (!write_all(a->fd, bytes.data(), bytes.size())) {
    return set_errno_error(errno, "append to a file set file");
  }
  return 0;
}

/* Read a range of one file of a file set; see sm1.h. */
int sm1::fileset_read(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                      uint32_t ver, std::string_view name, uint64_t offset,
                      uint64_t length, std::string &out) {
  out.clear();
  if (xct_check_active(s) != 0 || check_ver(ver) != 0 ||
      check_name(name) != 0) {
    return -1;
  }
  const store_t &st = session_store(s, storeid);
  if (!st.cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  fs::path path = set_dir(st.rdb, storeid, rg_id) /
                  (file_prefix(rg_id, ver) + std::string(name));
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    // A file a visible key names is missing: corruption.
    return errno == ENOENT
               ? set_error(sm1::SM_ERR_CORRUPT, "file set file {} is missing",
                           path.string())
               : set_errno_error(errno, "open a file set file");
  }
  defer { ::close(fd); };
  if (length == UINT64_MAX) {
    off_t end = ::lseek(fd, 0, SEEK_END);
    if (end < 0 || static_cast<uint64_t>(end) < offset) {
      return set_error(sm1::SM_ERR_CORRUPT, "file set file {} is short",
                       path.string());
    }
    length = static_cast<uint64_t>(end) - offset;
  }
  out.resize(length);
  size_t got = 0;
  while (got < length) {
    ssize_t r = ::pread(fd, out.data() + got, length - got,
                        static_cast<off_t>(offset + got));
    if (r < 0 && errno == EINTR) {
      continue;
    }
    if (r < 0) {
      out.clear();
      return set_errno_error(errno, "read a file set file");
    }
    if (r == 0) {
      out.clear();
      return set_error(sm1::SM_ERR_CORRUPT, "file set file {} is short",
                       path.string());
    }
    got += static_cast<size_t>(r);
  }
  return 0;
}

namespace {

/*
 * Put a version of file set (rg_id, ver)'s key: its payload, or a
 * tombstone with erase (../COLSTORE.md §4.5). A put is of a file set
 * never used, so
 * it reads nothing. An erase waits for a writer in flight, and
 * judges first-committer-wins as any write does above read
 * committed. Returns 0 or -1.
 */
int fs_write(sm1::session_t *s, uint64_t storeid, uint64_t rg_id, uint32_t ver,
             std::string_view payload, bool erase) {
  if (xct_check_active(s) != 0 || check_ver(ver) != 0) {
    return -1;
  }
  const store_t &st = session_store(s, storeid);
  if (!st.cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  if (!st.owner && xct_check_readonly(s) != 0) {
    return -1;
  }
  std::string uk = fs_userkey(rg_id, ver);
  // The latch names the key with its class: a row's userkey may
  // have the same bytes.
  std::string latch_key = std::string(1, key_class_fileset) + uk;
  std::unique_lock<std::mutex> latch(lock_latch(s->db, storeid, latch_key));
  if (erase) {
    // The newest version not dead decides: wait for one in flight.
    for (;;) {
      uint64_t inflight = 0, commit_ts = 0;
      bool live = false, own = false;
      {
        uint64_t epoch = db_read_enter(s->db);
        defer { db_read_leave(s->db, epoch); };
        rocksdb::ReadOptions ro;
        ro.prefix_same_as_start = true;
        std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
        for (it->Seek(version_bound(uk, '\x00', key_class_fileset));
             it->Valid(); it->Next()) {
          version_t v;
          version_decode_key(it->key(), &v);
          if (it->key()[0] != key_class_fileset || v.userkey != uk) {
            break;
          }
          if (!version_decode_value(it->value(), &v)) {
            return set_error(sm1::SM_ERR_CORRUPT, "malformed version value");
          }
          if (s->xid != 0 && v.xid == s->xid && !(v.flags & version_stamped)) {
            if (v.seq > s->seq_hwm) {
              continue;
            }
            own = true;
            live = !(v.flags & version_tombstone);
            break;
          }
          uint64_t ts = v.commit_ts;
          xct_state_t state = XCT_COMMITTED;
          if (!(v.flags & version_stamped)) {
            state = xct_status(s->db, v.xid, &ts);
          }
          if (state == XCT_ERROR) {
            return -1;
          }
          if (state == XCT_IN_FLIGHT) {
            inflight = v.xid;
            break;
          }
          if (state == XCT_COMMITTED) {
            live = !(v.flags & version_tombstone);
            commit_ts = ts;
            break;
          }
        }
        // An iterator that stops on an error looks like the end of the keys:
        // without this, a failed read would say the file set is not there.
        if (!it->status().ok()) {
          return set_status_error(it->status(), "read file set keys");
        }
      }
      if (inflight != 0) {
        latch.unlock();
        int waited = lock_wait_xact(s, inflight);
        if (waited != 0) {
          return lock_wait_error(s, waited);
        }
        latch.lock();
        continue;
      }
      if (!own && commit_ts > s->snapshot_ts &&
          s->level != sm1::xctlevel_t::read_committed) {
        latch.unlock();
        return xct_fail_retryable(s, sm1::SM_ERR_CONFLICT,
                                  "file set was changed by a transaction "
                                  "that committed after this one began");
      }
      if (!live) {
        return set_error(sm1::SM_ERR_NOTFOUND,
                         "file set ({}, {}) does not exist", rg_id, ver);
      }
      break;
    }
  }
  if (s->seq == UINT32_MAX) {
    return set_error(sm1::SM_ERR_INVALID, "too many writes in one transaction");
  }
  // The xid at the first write.
  if (s->xid == 0 && xct_alloc_xid(s) != 0) {
    return -1;
  }
  uint32_t seq = s->seq + 1;
  s->write_gen++;
  uint64_t wts;
  if (db_alloc_ts(s->db, &wts) != 0) {
    return -1;
  }
  std::string vkey = version_key(uk, wts, seq, key_class_fileset);
  std::string vval = version_value(erase ? version_tombstone : 0, s->xid,
                                   erase ? rocksdb::Slice() : payload);
  rocksdb::Status status =
      st.rdb->Put(xct_write_options(s, st), st.cf, vkey, vval);
  if (!status.ok()) {
    return set_status_error(status, "write a file set key");
  }
  // A put names the files: a commit keeps them.
  if (!erase) {
    s->fs_puts.push_back({storeid, rg_id, ver});
  }
  count_write(st, uk, vkey.size() + vval.size());
  s->seq = seq;
  s->seq_hwm = seq;
  s->wts_hi = wts;
  // A rollback to a savepoint erases it again.
  sm1::session_t::undo_t u{storeid, uk, wts, seq};
  u.cls = key_class_fileset;
  access_undo_add(s, std::move(u));
  if (st.owner) {
    s->temp_touched = true;
  }
  return 0;
}

} // namespace

/* Put a file set's key, naming its files; see sm1.h. */
int sm1::fileset_put(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                     uint32_t ver, std::string_view payload) {
  if (payload.size() > sm1::max_datalen) {
    return set_error(sm1::SM_ERR_INVALID, "value of {} bytes exceeds {}",
                     payload.size(), sm1::max_datalen);
  }
  // The set's files and their names are durable before the key names
  // them.
  if (xct_check_active(s) != 0 || appends_close(s, storeid, rg_id, ver) != 0) {
    return -1;
  }
  return fs_write(s, storeid, rg_id, ver, payload, false);
}

/* Erase a file set's key; see sm1.h. */
int sm1::fileset_erase(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                       uint32_t ver) {
  return fs_write(s, storeid, rg_id, ver, {}, true);
}

/* One file set, if the transaction sees it; see sm1.h. */
int sm1::fileset_get(sm1::session_t *s, uint64_t storeid, uint64_t rg_id,
                     uint32_t ver, std::string &payload) {
  payload.clear();
  if (xct_check_active(s) != 0 || check_ver(ver) != 0) {
    return -1;
  }
  const store_t &st = session_store(s, storeid);
  if (!st.cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  // A read, with the view of fileset_list.
  view_t view =
      s->view_latest || s->view_taken ? xct_view(s) : xct_read_view(s);
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  rocksdb::ReadOptions ro;
  ro.prefix_same_as_start = true;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  const std::string uk = fs_userkey(rg_id, ver);
  // The first visible version of the key decides it.
  for (it->Seek(version_bound(uk, '\x00', key_class_fileset)); it->Valid();
       it->Next()) {
    version_t v;
    version_decode_key(it->key(), &v);
    if (it->key()[0] != key_class_fileset || v.userkey != uk) {
      break;
    }
    if (!version_decode_value(it->value(), &v)) {
      return set_error(sm1::SM_ERR_CORRUPT, "malformed version value");
    }
    int r = access_visible(s->db, v, view, nullptr, nullptr);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      if (v.flags & version_tombstone) {
        return 0;
      }
      payload.assign(v.payload.data(), v.payload.size());
      return 1;
    }
  }
  if (!it->status().ok()) {
    return set_status_error(it->status(), "read file set keys");
  }
  return 0;
}

/* Open a listing to be read in batches; see sm1.h. */
int sm1::fileset_open(sm1::session_t *s, uint64_t storeid,
                      sm1::fileset_cursor_t &cursor) {
  cursor = sm1::fileset_cursor_t();
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (!session_store(s, storeid).cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist", storeid);
  }
  // A listing is a read: under a statement boundary the first one takes the
  // statement's snapshot, so the reads after it see the same state. Under
  // view_latest or view_snapshot its state is read, and no snapshot is taken.
  const view_t view =
      s->view_latest || s->view_taken ? xct_view(s) : xct_read_view(s);
  cursor.storeid = storeid;
  cursor.snapshot_ts = view.snapshot_ts;
  cursor.seq_hwm = view.seq_hwm;
  return 0;
}

/*
 * The next batch of a listing; see sm1.h.
 * 1. Seek to the cursor's key. No iterator is kept between batches: a long
 *    scan would hold RocksDB's files with it.
 * 2. The first version of each file set's key that the cursor's view sees
 *    decides the set: a payload is given, a tombstone is not.
 * 3. At the end of a batch, move the cursor past the last set's key, and so
 *    past its older versions.
 */
int sm1::fileset_next(sm1::session_t *s, sm1::fileset_cursor_t &cursor,
                      size_t max_sets, size_t max_bytes,
                      std::vector<sm1::fileset_t> &out) {
  out.clear();
  if (xct_check_active(s) != 0) {
    return -1;
  }
  if (cursor.done) {
    return 0;
  }
  const store_t &st = session_store(s, cursor.storeid);
  if (!st.cf) {
    return set_error(sm1::SM_ERR_NOTFOUND, "store {} does not exist",
                     cursor.storeid);
  }
  // The view of the open, less the own writes undone since.
  const view_t view = {cursor.snapshot_ts, s->xid,
                       std::min(s->seq_hwm, cursor.seq_hwm)};
  uint64_t epoch = db_read_enter(s->db);
  defer { db_read_leave(s->db, epoch); };
  // 1. The cursor's key.
  rocksdb::ReadOptions ro;
  ro.total_order_seek = true;
  std::string hi(1, key_class_fileset + 1);
  rocksdb::Slice upper(hi);
  ro.iterate_upper_bound = &upper;
  std::unique_ptr<rocksdb::Iterator> it(st.rdb->NewIterator(ro, st.cf));
  // 2. The first visible version of each file set's key decides it.
  std::string decided;
  size_t bytes = 0;
  for (it->Seek(version_bound(fs_userkey(cursor.rg_id, cursor.ver), '\x00',
                              key_class_fileset));
       it->Valid(); it->Next()) {
    version_t v;
    version_decode_key(it->key(), &v);
    sm1::fileset_t f;
    if (!fileset_userkey_decode({v.userkey.data(), v.userkey.size()}, f.rg_id,
                                f.ver)) {
      continue;
    }
    std::string uk(v.userkey.data(), v.userkey.size());
    if (uk == decided) {
      continue;
    }
    if (!version_decode_value(it->value(), &v)) {
      return set_error(sm1::SM_ERR_CORRUPT, "malformed version value");
    }
    int r = access_visible(s->db, v, view, nullptr, nullptr);
    if (r < 0) {
      return -1;
    }
    if (r == 1) {
      decided = uk;
      if (!(v.flags & version_tombstone)) {
        f.payload.assign(v.payload.data(), v.payload.size());
        bytes += f.payload.size();
        out.push_back(std::move(f));
        // 3. The batch is full.
        if (out.size() >= max_sets || bytes >= max_bytes) {
          cursor.rg_id = out.back().rg_id;
          cursor.ver = out.back().ver + 1;
          return 0;
        }
      }
    }
  }
  if (!it->status().ok()) {
    return set_status_error(it->status(), "read file set keys");
  }
  cursor.done = true;
  return 0;
}

/* The file sets of a store the transaction sees; see sm1.h. */
int sm1::fileset_list(sm1::session_t *s, uint64_t storeid,
                      std::vector<sm1::fileset_t> &out) {
  out.clear();
  sm1::fileset_cursor_t cursor;
  if (sm1::fileset_open(s, storeid, cursor) != 0) {
    return -1;
  }
  return sm1::fileset_next(s, cursor, SIZE_MAX, SIZE_MAX, out);
}
