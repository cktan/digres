/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * aa_acl.cc -- ACLs as pg_global keeps them: their text, their items,
 * what two of them grant alike, and the one an object keeps none of.
 */
#include <charconv>

#include "aa.h"

/*
 * An ACL as pg_global keeps it, from its items: "grantee,grantor,privs"
 * each, by role oid, space-separated, so a role's rename leaves it be.
 */
std::string aa_acl_text(const std::vector<aa_acl_item_t> &items) {
  std::string out;

  for (const aa_acl_item_t &i : items) {
    if (!out.empty())
      out += ' ';
    out += std::to_string(i.grantee) + ',' + std::to_string(i.grantor) + ',' +
           std::to_string(i.privs);
  }
  return out;
}

/*
 * The number at *p, into *out, and *p past it: false if there is none, or
 * it is too large for *out. from_chars(), not sscanf(): an ACL is read at
 * each privilege check.
 */
template <typename T>
static bool number(const char **p, const char *end, T *out) {
  std::from_chars_result r = std::from_chars(*p, end, *out);

  *p = r.ptr;
  return std::errc() == r.ec;
}

/* Whether c is at *p, and *p past it if so. */
static bool skip(const char **p, const char *end, char c) {
  if (*p == end || c != **p)
    return false;
  ++*p;
  return true;
}

/*
 * The items of an ACL as pg_global keeps it (aa_acl_text()), up to the
 * first that is not "grantee,grantor,privs" with a space or the end after
 * it, each number in its field's range.
 */
std::vector<aa_acl_item_t> aa_acl_items(const std::string &text) {
  std::vector<aa_acl_item_t> out;
  const char *p = text.data();
  const char *end = p + text.size();

  while (p != end) {
    aa_acl_item_t item;

    if (!number(&p, end, &item.grantee) || !skip(&p, end, ',') ||
        !number(&p, end, &item.grantor) || !skip(&p, end, ',') ||
        !number(&p, end, &item.privs) || (p != end && ' ' != *p))
      break;
    out.push_back(item);
    while (skip(&p, end, ' ')) {
    }
  }
  return out;
}

/*
 * The items of a granted in b too, each with the privileges both grant:
 * what the two ACLs grant alike.
 */
std::vector<aa_acl_item_t>
aa_acl_intersect(const std::vector<aa_acl_item_t> &a,
                 const std::vector<aa_acl_item_t> &b) {
  std::vector<aa_acl_item_t> out;

  for (const aa_acl_item_t &x : a)
    for (const aa_acl_item_t &y : b)
      if (x.grantee == y.grantee && x.grantor == y.grantor &&
          0 != (x.privs & y.privs))
        out.push_back({x.grantee, x.grantor, x.privs & y.privs});
  return out;
}

/*
 * The ACL an object of class classid owned by owner has when it keeps
 * none, as PostgreSQL's acldefault() makes it, with no grant option.
 */
std::vector<aa_acl_item_t> aa_acl_default(aa_class_t classid, aa_oid_t owner) {
  switch (classid) {
  case AA_CLASS_RELATION:
    return {{owner, owner, AA_ALL_RIGHTS_RELATION}};
  case AA_CLASS_NAMESPACE:
    return {{owner, owner, AA_ALL_RIGHTS_SCHEMA}};
  case AA_CLASS_DATABASE:
    return {{AA_PUBLIC, owner, AA_CREATE_TEMP | AA_CONNECT},
            {owner, owner, AA_ALL_RIGHTS_DATABASE}};
  case AA_CLASS_NONE:
    break;
  }
  return {};
}
