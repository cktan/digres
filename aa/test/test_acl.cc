/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * test_acl.cc -- ACLs as pg_global keeps them: their text, the
 * default one, and what two grant alike.
 */
#include "doctest.h"

#include "aa.h"

// Verify that an ACL's text reads back as the items it was made of.
// 1. Make the text of two items, one with a grant option bit.
// 2. Read the items back from it, and from the empty text.
// 3. Confirm each item is as made, and the empty text has none.
TEST_CASE("acl: text round trip") {
  // 1.
  std::vector<aa_acl_item_t> items = {
      {16384, 10, AA_SELECT | AA_INSERT},
      {AA_PUBLIC, 10, AA_SELECT | (AA_SELECT << 32)}};
  std::string text = aa_acl_text(items);
  CHECK("16384,10,3 0,10,8589934594" == text);

  // 2.
  std::vector<aa_acl_item_t> back = aa_acl_items(text);

  // 3.
  REQUIRE(2 == back.size());
  for (size_t i = 0; i < 2; i++) {
    CHECK(items[i].grantee == back[i].grantee);
    CHECK(items[i].grantor == back[i].grantor);
    CHECK(items[i].privs == back[i].privs);
  }
  CHECK(aa_acl_items("").empty());
}

// Verify that reading an ACL's text stops at the first item that is not
// "grantee,grantor,privs", keeping those before it, and takes items
// apart by any number of spaces.
// 1. Read text whose second item has an empty field, one whose second has
//    a sign, and one cut short.
// 2. Confirm the first two keep one item each, the third none.
// 3. Read two items two spaces apart; confirm both.
TEST_CASE("acl: text malformed") {
  // 1.
  std::vector<aa_acl_item_t> empty = aa_acl_items("16384,10,2 ,10,2");
  std::vector<aa_acl_item_t> sign = aa_acl_items("16384,10,2 -1,10,2");
  std::vector<aa_acl_item_t> cut = aa_acl_items("16384,10");

  // 2.
  REQUIRE(1 == empty.size());
  CHECK(16384 == empty[0].grantee);
  CHECK(2 == empty[0].privs);
  CHECK(1 == sign.size());
  CHECK(cut.empty());

  // 3.
  CHECK(2 == aa_acl_items("16384,10,2  0,10,2").size());
}

// Verify that an item is read only if all of it is right: its numbers in
// range, and a space or the end after it (issue 1.76).
// 1. Read text whose second item ends in a letter or a comma, or has a
//    number too large for its field. The first item is kept, as it was, and
//    the second and the third are not.
// 2. Read an item of that kind alone: there is none.
// 3. Read the largest number of each field: it is right.
TEST_CASE("acl: an item with a bad end or a number too large") {
  for (std::string bad :
       {"16385,10,2x", "16385,10,2,", "16385,10,2\t", "4294967296,10,2",
        "16385,4294967296,2", "16385,10,18446744073709551616",
        "16385,10,99999999999999999999999", "99999999999999999999999,10,2"}) {
    CAPTURE(bad);
    // 1.
    std::vector<aa_acl_item_t> items =
        aa_acl_items("16384,10,2 " + bad + " 16386,10,2");
    CHECK(1 == items.size());
    REQUIRE(!items.empty());
    CHECK(16384 == items[0].grantee);
    CHECK(10 == items[0].grantor);
    CHECK(2 == items[0].privs);
    // 2.
    CHECK(aa_acl_items(bad).empty());
  }

  // 3.
  std::vector<aa_acl_item_t> most =
      aa_acl_items("4294967295,4294967295,18446744073709551615");
  REQUIRE(1 == most.size());
  CHECK(UINT32_MAX == most[0].grantee);
  CHECK(UINT32_MAX == most[0].grantor);
  CHECK(UINT64_MAX == most[0].privs);
}

// Verify that an object with no ACL gets PostgreSQL's acldefault().
// 1. Ask for a table's, a schema's and a database's default.
// 2. Confirm the owner has all rights of the class, and a database
//    grants PUBLIC CONNECT and TEMPORARY.
// 3. Confirm an object of no class grants nothing.
TEST_CASE("acl: default") {
  // 1.
  auto rel = aa_acl_default(AA_CLASS_RELATION, 20000);
  auto nsp = aa_acl_default(AA_CLASS_NAMESPACE, 20000);
  auto db = aa_acl_default(AA_CLASS_DATABASE, 20000);

  // 2.
  REQUIRE(1 == rel.size());
  CHECK(AA_ALL_RIGHTS_RELATION == rel[0].privs);
  CHECK(20000 == rel[0].grantee);
  REQUIRE(1 == nsp.size());
  CHECK(AA_ALL_RIGHTS_SCHEMA == nsp[0].privs);
  REQUIRE(2 == db.size());
  CHECK(AA_PUBLIC == db[0].grantee);
  CHECK((AA_CONNECT | AA_CREATE_TEMP) == db[0].privs);
  CHECK(AA_ALL_RIGHTS_DATABASE == db[1].privs);

  // 3.
  CHECK(aa_acl_default(AA_CLASS_NONE, 20000).empty());
}

// Verify that intersecting two ACLs keeps only what both grant.
// 1. Make one ACL granting a role SELECT and UPDATE, another PUBLIC
//    SELECT; another granting the role SELECT and INSERT.
// 2. Intersect them.
// 3. Confirm only the role's SELECT is left.
TEST_CASE("acl: intersect") {
  // 1.
  std::vector<aa_acl_item_t> a = {{16384, 10, AA_SELECT | AA_UPDATE},
                                  {AA_PUBLIC, 10, AA_SELECT}};
  std::vector<aa_acl_item_t> b = {{16384, 10, AA_SELECT | AA_INSERT}};

  // 2.
  auto both = aa_acl_intersect(a, b);

  // 3.
  REQUIRE(1 == both.size());
  CHECK(16384 == both[0].grantee);
  CHECK(AA_SELECT == both[0].privs);
}
