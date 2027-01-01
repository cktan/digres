/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * aa_objects.cc -- every object's entry, in pages that states share: a
 * commit copies the pages it changes, and no other (AA_DESIGN.md section
 * 3).
 */
#include <algorithm>

#include <assert.h>

#include "aa.h"

/* How many neighboring oids of a database share a page. */
static constexpr aa_oid_t PAGE_OIDS = 256;

/* The key of the page the entry of key is in. */
static aa_key_t page_key(const aa_key_t &key) {
  return aa_key_t(key.first, key.second / PAGE_OIDS);
}

/* The first page of pages at or after the page key at. */
template <typename V> static auto page_at(V &pages, const aa_key_t &at) {
  return std::lower_bound(
      pages.begin(), pages.end(), at,
      [](const auto &page, const aa_key_t &k) { return page.key < k; });
}

/* The entry of key, or NULL if it has none. */
const aa_object_t *aa_objects_t::find(const aa_key_t &key) const {
  auto page = page_at(m_pages, page_key(key));

  if (m_pages.end() == page || page_key(key) != page->key)
    return NULL;
  auto o = std::lower_bound(
      page->entries->begin(), page->entries->end(), key.second,
      [](const aa_object_t &e, aa_oid_t objid) { return e.objid < objid; });
  return page->entries->end() == o || key.second != o->objid ? NULL : &*o;
}

/* The number of entries. */
size_t aa_objects_t::size() const {
  size_t n = 0;

  for (const page_t &page : m_pages)
    n += page.entries->size();
  return n;
}

/* The keys of the entries of the database dbid. */
std::vector<aa_key_t> aa_objects_t::keys_of(uint64_t dbid) const {
  std::vector<aa_key_t> keys;

  for (auto page = page_at(m_pages, aa_key_t(dbid, 0));
       m_pages.end() != page && dbid == page->key.first; ++page)
    for (const aa_object_t &o : *page->entries)
      keys.emplace_back(dbid, o.objid);
  return keys;
}

/*
 * Apply changes, which are in the order of their keys. A page may be
 * another state's too, so it is never written: a new one takes its place.
 * 1. Take the changes of one page.
 * 2. Merge them with the page's entries, both in order, into a new page.
 * 3. Put the new page in the old one's place; remove a page left empty.
 */
void aa_objects_t::apply(const aa_entry_changes_t &changes) {
  for (auto c = changes.begin(); changes.end() != c;) {
    // 1.
    const aa_key_t at = page_key(c->first);
    auto end_of_page = c;
    size_t n = 0;
    for (; changes.end() != end_of_page && at == page_key(end_of_page->first);
         ++end_of_page)
      n++;
    auto page = page_at(m_pages, at);
    const bool had = m_pages.end() != page && at == page->key;
    auto next = std::make_shared<std::vector<aa_object_t>>();

    // 2.
    const aa_object_t *o = had ? page->entries->data() : NULL;
    const aa_object_t *end = had ? o + page->entries->size() : NULL;
    next->reserve(n + (end - o));
    for (; end_of_page != c; ++c) {
      const auto &[key, object] = *c;
      for (; end != o && o->objid < key.second; ++o)
        next->push_back(*o);
      if (end != o && o->objid == key.second)
        ++o; // replaced, or gone
      if (NULL != object) {
        assert(aa_key_t(object->dbid, object->objid) == key);
        next->push_back(*object);
      }
    }
    next->insert(next->end(), o, end);

    // 3.
    if (had && next->empty())
      m_pages.erase(page);
    else if (had)
      page->entries = std::move(next);
    else if (!next->empty())
      m_pages.insert(page, page_t{at, std::move(next)});
  }
}

/* Remove every entry of the database dbid: its pages are its alone. */
void aa_objects_t::drop_database(uint64_t dbid) {
  m_pages.erase(page_at(m_pages, aa_key_t(dbid, 0)),
                page_at(m_pages, aa_key_t(dbid + 1, 0)));
}
