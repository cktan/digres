/*
 * Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */

/*
 * sm2.h -- the sm type and tuple level's public C++ API, in
 * namespace sm2 (SM2_DESIGN.md): the four steps of SM2_DESIGN.md
 * TYPE.md §9, the types, their keys, the tuple codec and the rels.
 *
 * Conventions that hold throughout, as in sm1.h:
 *
 *   - A datum is its native bytes: PostgreSQL's representation
 *     of the value, little-endian, passed as a std::string_view
 *     (TYPE.md §5.1). A variable-length datum is its payload
 *     alone, with no varlena header.
 *   - A call that can fail returns 0 or -1, and records the error
 *     in sm1's error state: sm1::errnum() and sm1::errmsg() report
 *     it, as they do for every level (DESIGN.md §5 at the top
 *     level).
 *   - A typmod of -1 means none, as in PostgreSQL.
 */
#ifndef SM2_H
#define SM2_H

#include "sm1.h"
#include "ty_chunk.h"

#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sm2 {

/*
 * A collation, for the keys of text and varchar (SM2_DESIGN.md
 * ../LSMINDEX.md §2.3): ICU's order for a locale, or byte order. nullptr is byte
 * order too, PostgreSQL's C collation.
 */
struct collation_t;

/*
 * Open the collation for locale: a BCP 47 language tag, such as
 * "en-US" or "und-u-ks-level2", or "C" or "POSIX" for byte order.
 * Non-deterministic, strings ICU calls equal are equal, and share a
 * key; byte order cannot be. A locale ICU has no data for is
 * refused. With expected_version non-empty, a collation whose
 * ICU version differs is refused (../LSMINDEX.md §2.3); byte order
 * has no version. Returns 0 with the collation in out, or -1.
 */
int collation_open(std::string_view locale, bool deterministic,
                   std::string_view expected_version, collation_t*& out);

/* Close a collation from collation_open; nullptr is a no-op. */
void collation_close(collation_t* collation);

/* The collation's ICU version, for the schema to record; "" for C. */
std::string_view collation_version(const collation_t* collation);

/*
 * A type, as a descriptor of functions in pg_type's shape
 * (TYPE.md §5.3). Adding a type is adding a descriptor.
 */
struct type_t {
    uint8_t     code;   /* frozen on-disk type code (TYPE.md §3) */
    const char* name;   /* its name: PostgreSQL's, e.g. "int4",
                           but for decimal64 and decimal128 */
    int16_t     len;    /* width in bytes; -1 if variable */
    bool        byval;  /* passed by value in PostgreSQL */
    uint8_t     align;  /* alignment in bytes: 1, 2, 4 or 8 */

    /*
     * Parse PostgreSQL's canonical text for a value into its
     * datum, or fail with SM_ERR_INVALID. Only the canonical form
     * -- what PostgreSQL prints, with DateStyle ISO, IntervalStyle
     * iso_8601 and, for timestamptz, TimeZone UTC -- is accepted
     * (TYPE.md §9 step 1). A precision typmod bounds the fraction
     * digits a time or timestamp may carry (TYPE.md §3.8).
     */
    int (*in)(std::string_view text, int32_t typmod, std::string& datum);

    /* Print a datum as PostgreSQL's canonical text. */
    int (*out)(std::string_view datum, int32_t typmod, std::string& text);

    /* The type's total order: negative, zero, or positive. */
    int (*cmp)(std::string_view a, std::string_view b, int32_t typmod);

    /*
     * Append the datum's ascending key (TYPE.md §3): bytes whose
     * memcmp order is the type's order, injective up to what
     * PostgreSQL calls equal, and prefix-free. Only text and
     * varchar look at the collation; nullptr is byte order.
     */
    int (*key_encode)(std::string_view datum, int32_t typmod,
                      const collation_t* collation, std::string& key);

    /*
     * Read one ascending key from the front of key, advancing past
     * it, into the datum it encodes. Where the key folds datums
     * PostgreSQL calls equal -- a float's -0 and its NaNs -- the
     * datum is the one the key keeps (TYPE.md §3.3). A text key
     * under a non-deterministic collation keeps no datum, and
     * fails with SM_ERR_INVALID (TYPE.md §3.5). A fixed-width
     * type's sets datum; a variable-width one's appends to it,
     * which may hold room for a varlena header already
     * (decode_key_front).
     */
    int (*key_decode)(std::string_view& key, int32_t typmod,
                      const collation_t* collation, std::string& datum);

    /*
     * Whether typmod is one the type accepts, as PostgreSQL's
     * typmodin checks a declared modifier; nullptr accepts any.
     */
    bool (*typmod_valid)(int32_t typmod) = nullptr;

    /*
     * Not filled yet (TYPE.md §5.3): nullptr until the step
     * that needs each one.
     */
    uint64_t (*hash)(std::string_view datum, int32_t typmod) = nullptr;
    int (*recv)(std::string_view wire, int32_t typmod,
                std::string& datum) = nullptr;
    int (*send)(std::string_view datum, int32_t typmod,
                std::string& wire) = nullptr;
};

/* The types built so far. */
extern const type_t type_bool;        /* code 1 */
extern const type_t type_int2;        /* code 2 */
extern const type_t type_int4;        /* code 3 */
extern const type_t type_int8;        /* code 4 */
extern const type_t type_float4;      /* code 5 */
extern const type_t type_float8;      /* code 6 */
                                      /* code 7, decimal, retired */
extern const type_t type_text;        /* code 8 */
extern const type_t type_varchar;     /* code 9 */
extern const type_t type_bytea;       /* code 10 */
extern const type_t type_date;        /* code 11 */
extern const type_t type_time;        /* code 12 */
extern const type_t type_timestamp;   /* code 13 */
extern const type_t type_timestamptz; /* code 14 */
extern const type_t type_interval;    /* code 15 */
extern const type_t type_uuid;        /* code 16 */
extern const type_t type_decimal64;   /* code 17 */
extern const type_t type_decimal128;  /* code 18 */
extern const type_t type_bpchar;      /* code 19, PostgreSQL's char(n) */
extern const type_t type_name;        /* code 20, PostgreSQL's name */

/* The type with this code, or nullptr if there is none. */
const type_t* type_by_code(uint8_t code);

/*
 * A datum's width in bytes under typmod: the type's len, -1 for a
 * variable-width type; 0 if typmod is not valid for the type.
 */
int32_t datum_width(const type_t* type, int32_t typmod);

/* One column of a key: its type and how it sorts (TYPE.md §2). */
struct key_column_t {
    const type_t*       type;
    int32_t             typmod;
    const collation_t*  collation;   /* text, varchar; nullptr: bytes */
    bool                desc;        /* descending */
    bool                nulls_first; /* nulls before every value */
};

/*
 * A datum, as PostgreSQL's Datum: an 8-byte scalar value or pointer
 * (postgres.h). For a by-value type (type_t::byval is true), the value
 * itself fits in the datum_t (cast to/from int2, int4, int8, bool,
 * float4, float8,
 * date, time, timestamp, timestamptz).
 * For a by-reference type (type_t::byval is false), datum_t is a pointer
 * (reinterpret_cast<const char*>) to its bytes: fixed-width bytes for
 * uuid, interval, decimal; or a PostgreSQL varlena (header included)
 * for text, varchar, bytea.
 */
using datum_t = uintptr_t;

/* int8, float8 and the 8-byte time types are passed by value. */
static_assert(sizeof(datum_t) == 8, "a datum_t must hold 8 bytes");

/*
 * A by-value datum narrower than 8 bytes is sign-extended, as
 * PostgreSQL's Int16GetDatum and Int32GetDatum extend theirs, so
 * that a datum built here is bit for bit the one PostgreSQL would
 * build: -1 is all ones at any width. Code that compares datums
 * whole, as PostgreSQL's datumIsEqual does, then sees one value
 * and not two. A float4 is extended as the int4 its bits make,
 * which is what Float4GetDatum does; a bool is 0 or 1. Reading a
 * datum takes its low bytes and is the same either way.
 */
inline datum_t datum_from_int16(int16_t val) {
    return static_cast<datum_t>(static_cast<int64_t>(val));
}
inline datum_t datum_from_int32(int32_t val) {
    return static_cast<datum_t>(static_cast<int64_t>(val));
}
inline datum_t datum_from_int64(int64_t val) {
    datum_t d = 0;
    std::memcpy(&d, &val, sizeof(val));
    return d;
}
inline datum_t datum_from_uint64(uint64_t val) {
    return static_cast<datum_t>(val);
}
inline datum_t datum_from_bool(bool val) {
    datum_t d = 0;
    uint8_t b = val ? 1 : 0;
    std::memcpy(&d, &b, 1);
    return d;
}
inline datum_t datum_from_float(float val) {
    int32_t bits;
    std::memcpy(&bits, &val, sizeof(val));
    return datum_from_int32(bits);
}
inline datum_t datum_from_double(double val) {
    datum_t d = 0;
    std::memcpy(&d, &val, sizeof(val));
    return d;
}
inline datum_t datum_from_ptr(const void* ptr) {
    return reinterpret_cast<datum_t>(ptr);
}

inline int16_t datum_to_int16(datum_t d) {
    int16_t val;
    std::memcpy(&val, &d, sizeof(val));
    return val;
}
inline int32_t datum_to_int32(datum_t d) {
    int32_t val;
    std::memcpy(&val, &d, sizeof(val));
    return val;
}
inline int64_t datum_to_int64(datum_t d) {
    int64_t val;
    std::memcpy(&val, &d, sizeof(val));
    return val;
}
inline bool datum_to_bool(datum_t d) {
    uint8_t b;
    std::memcpy(&b, &d, 1);
    return b != 0;
}
inline float datum_to_float(datum_t d) {
    float val;
    std::memcpy(&val, &d, sizeof(val));
    return val;
}
inline double datum_to_double(datum_t d) {
    double val;
    std::memcpy(&val, &d, sizeof(val));
    return val;
}
inline const void* datum_to_ptr(datum_t d) {
    return reinterpret_cast<const void*>(d);
}

/*
 * The bytes a non-null datum_t of type under typmod stands for, as
 * the tuple and key encodings read them: a by-value type's width
 * of bytes inside d itself -- so out views d, which must outlive
 * it -- a fixed-width by-reference type's width of bytes at the
 * pointer, or the varlena at the pointer, header included, as long
 * as its header says. Fails with SM_ERR_INVALID on a typmod the
 * type refuses, a null pointer, or a varlena this codec cannot
 * read: a compressed one, a TOAST pointer that is not sm2's, or a
 * malformed header. One of sm2's TOAST pointers is given as it is,
 * toast_ptr_len bytes, and an annex pointer, annex_ptr_len bytes.
 */
int datum_bytes(const type_t* type, int32_t typmod, const datum_t& d,
                std::string_view& out);

/*
 * Append the key of datums under cols (TYPE.md §2): per column, a
 * null marker and the type's key, inverted for a descending
 * column, joined end to end. memcmp over two keys of one cols
 * orders them column by column.
 */
int encode_key(std::span<const key_column_t> cols,
               std::span<const datum_t> datums, std::span<const bool> isnull,
               std::string& key);

/*
 * The share of sm1::max_keylen a key's columns may use
 * (../LSMINDEX.md §2.4): every sm1 key starts with a 2-byte object
 * relid, and an index entry that names its row in its key ends
 * with the row's key, at most suffix bytes: id_len in a table
 * keyed by _id, max_pk_len in one keyed by a primary key.
 */
constexpr size_t relid_len = 2;
constexpr size_t id_len = 8;
constexpr size_t key_budget(size_t suffix) {
    return sm1::max_keylen - relid_len - suffix;
}

/*
 * What encode_key does with a key longer than its budget: refuse
 * it, as a unique index's key must be exact, or cut it to the
 * budget, as a non-unique index's may be, for sm3 to flag and
 * recheck (../LSMINDEX.md §2.4).
 */
enum class overflow_t { refuse, truncate };

/*
 * encode_key, the columns' bytes held to max_len. Over it, refuse
 * fails with SM_ERR_KEYTOOLONG and leaves key as it was; truncate
 * keeps the first max_len bytes, which order as a coarsening of
 * the whole key, and sets cut. cut is false otherwise.
 */
int encode_key(std::span<const key_column_t> cols,
               std::span<const datum_t> datums, std::span<const bool> isnull,
               size_t max_len, overflow_t overflow, std::string& key,
               bool& cut);

/*
 * One attribute of a table's schema (TUPLE.md §10): its type,
 * whether it has been dropped, and what a row written before it
 * was added reads it as -- std::nullopt for null, or the value
 * PostgreSQL keeps as attmissingval, a varlena if the type's width
 * is variable. Attributes are only ever appended, and a dropped
 * one keeps its place.
 */
struct attribute_t {
    const type_t*              type;
    int32_t                    typmod;
    bool                       dropped;
    std::optional<std::string> missing;
};

/*
 * A variable-width datum as the tuple codec takes and gives it:
 * a varlena in PostgreSQL's own bytes (VARLENA.md, PostgreSQL's
 * varatt.h), so PostgreSQL can read one in place.
 * Its first byte says what it is, and its header holds its length,
 * the header's own bytes included:
 *
 *   xxxxxxx1  1-byte header, up to 126 bytes of data
 *   xxxxxx00  4-byte little-endian header, up to 1 GB
 *   xxxxxx10  4-byte header, compressed -- not built yet
 *   00000001  a TOAST pointer: a vartag byte, then the pointer
 *             (toast_ptr_t, or annex_ptr_t, below)
 *
 * A type's own functions take the data after the header,
 * varlena_payload's.
 */
constexpr char varlena_toast = '\x01';

/*
 * A varlena holding datum, in its shortest form: the 1-byte
 * header up to 126 bytes, the 4-byte one past that.
 */
std::string make_varlena(std::string_view datum);

/* The bytes left before a datum for its varlena header. */
constexpr size_t varlena_room = 4;

/*
 * A varlena made in place, as make_varlena makes it: buf holds
 * varlena_room bytes, then the datum. The header is written into
 * the room, and the varlena begins at the pointer returned, valid
 * while buf is.
 */
const char* varlena_in_room(std::string& buf);

/* True if v is a TOAST pointer: its first byte is varlena_toast. */
bool varlena_is_toast(std::string_view v);

/*
 * The data of an uncompressed varlena, after its 1- or 4-byte
 * header; empty for anything else, which callers check first.
 */
std::string_view varlena_payload(std::string_view v);

/*
 * sm2's TOAST pointer (../TOAST.md §2): what a tuple holds in
 * place of a datum stored out of line. It is a varlena of
 * toast_ptr_len bytes: varlena_toast, the vartag toast_tag --
 * PostgreSQL's own are 1, 2, 3 and 18 -- then len, storeid and id,
 * little-endian. len is the datum's length, its varlena header
 * left out; storeid the sm1 store that holds it, so a pointer
 * carried to another table is known for what it is; id names the
 * datum there, and is never given to another.
 */
constexpr uint8_t toast_tag     = 0x40;
constexpr size_t  toast_ptr_len = 22;

struct toast_ptr_t {
    uint32_t len;
    uint64_t storeid;
    uint64_t id;
};

/* The pointer p as a varlena, toast_ptr_len bytes. */
std::string make_toast_ptr(const toast_ptr_t& p);

/* The pointer the varlena v is, in out: false if it is not one of sm2's. */
bool parse_toast_ptr(std::string_view v, toast_ptr_t& out);

/*
 * An annex pointer (../../COLANNEX_PLAN.md §4): what a CG of a column
 * store table holds in place of a value past col_max_value bytes,
 * which the annex of its RG version holds. It is a varlena of
 * annex_ptr_len bytes: varlena_toast, the vartag annex_tag, then
 * size, storeid, rg_id, ver and address, little-endian, ver one
 * byte. size is the value's length, its varlena header left out, in
 * the bytes where a TOAST pointer holds its len; storeid, rg_id and
 * ver name the file set of the annex; address is the annex address
 * of the value's record.
 */
constexpr uint8_t annex_tag     = 0x41;
constexpr size_t  annex_ptr_len = 31;

struct annex_ptr_t {
    uint32_t size;
    uint64_t storeid;
    uint64_t rg_id;
    uint32_t ver;
    uint64_t address;
};

/* The pointer p as a varlena, annex_ptr_len bytes; p.ver fits a byte. */
std::string make_annex_ptr(const annex_ptr_t& p);

/* The annex pointer the varlena v is, in out: false if it is not one. */
bool parse_annex_ptr(std::string_view v, annex_ptr_t& out);

/*
 * The annex of an RG version (../../COLANNEX_PLAN.md §5): its records
 * end to end, from annex address 0, each the CRC32C of a value, 4
 * bytes little-endian, then the value's bytes. Annex file n is a
 * header of annex_header_len bytes, its build's magic, then addresses
 * n * file_bytes to (n + 1) * file_bytes - 1, so all files but the
 * last are full; a record that does not fit goes on in the next file.
 * file_bytes is annex_file_bytes, but in a unit test; a debug build's
 * is smaller, so that its tests reach a second file
 * (../../../BUILDING.md).
 */
#ifdef NDEBUG
constexpr uint64_t annex_file_bytes = uint64_t{1} << 30;
#else
constexpr uint64_t annex_file_bytes = uint64_t{4} << 20;
#endif

/* The bytes of an annex file's header: its magic. */
constexpr uint64_t annex_header_len = 4;

/* The longest value an annex holds: PostgreSQL's, 1 GB. */
constexpr uint64_t annex_max_value = uint64_t{1} << 30;

/* Append bytes at the end of annex file n: 0, or -1 with the error set. */
using annex_append_fn = std::function<int(uint32_t n, std::string_view bytes)>;

/*
 * Read length bytes at offset of annex file n into out: 0, or -1 with
 * the error set, SM_ERR_CORRUPT for a file too short.
 */
using annex_read_fn = std::function<int(uint32_t n, uint64_t offset,
                                        uint64_t length, std::string& out)>;

/* The annex of the RG version (storeid, rg_id, ver) being written. */
struct annex_writer_t {
    uint64_t        storeid    = 0;
    uint64_t        rg_id      = 0;
    uint32_t        ver        = 0;
    uint64_t        file_bytes = annex_file_bytes;
    uint64_t        size       = 0; /* bytes appended: the next address */
    annex_append_fn append;
};

/* The name of annex file n in its file set: "annex.<n>". */
std::string annex_file_name(uint32_t n);

/*
 * Append value's record to the annex w, and give its annex pointer, a
 * varlena, in ptr. A value past annex_max_value is SM_ERR_INVALID.
 * Returns 0 or -1; after a failure, w takes no more.
 */
int annex_add(annex_writer_t& w, std::string_view value, std::string& ptr);

/*
 * The value the annex pointer p names, read by read from an annex of
 * file_bytes files, into out: its bytes, with no varlena header. A
 * record whose CRC32C does not match, or that a file is too short
 * for, is SM_ERR_CORRUPT; so is a pointer that annex_add makes none
 * of, which is refused before any memory is reserved. Returns 0 or
 * -1.
 */
int annex_read(const annex_ptr_t& p, const annex_read_fn& read,
               std::string& out, uint64_t file_bytes = annex_file_bytes);

/*
 * A writer of the annex of file set (rg_id, ver) of store storeid,
 * appending through sm1::fileset_append in the session's transaction.
 */
annex_writer_t annex_writer(sm1::session_t* session, uint64_t storeid,
                            uint64_t rg_id, uint32_t ver);

/*
 * The value the annex pointer p names, read through sm1::fileset_read
 * in the session's transaction, into out, as annex_read gives it.
 */
int annex_fetch(sm1::session_t* session, const annex_ptr_t& p,
                std::string& out);

/*
 * When a row is moved out of line, and how (../TOAST.md §2). A
 * tuple longer than toast_threshold has its longest datums moved
 * out, longest first, until it is not, but none shorter than
 * toast_min. The entries of its nulls do not count, as they hold
 * no data, unless the tuple with them is longer than max_tup_len. A
 * datum out of line is cut into chunks of toast_chunk bytes, each
 * one sm1 key.
 */
constexpr size_t toast_threshold = 2000;
constexpr size_t toast_min       = 64;
constexpr size_t toast_chunk     = 8192;

/*
 * The longest tuple, TOAST aside (TUPLE.md §1): the furthest a
 * 2-byte slot reaches.
 */
constexpr size_t max_tup_len = 65535;

/* The most attributes a tuple has: its header's 13 bits (TUPLE.md §2). */
constexpr size_t max_natts = 8191;

/* How a tuple's reader takes an attribute from its entry. */
enum class attr_kind_t : uint8_t {
    byval1, /* a by-value datum of 1, 2, 4 or 8 bytes */
    byval2,
    byval4,
    byval8,
    byref,   /* a fixed-width datum, by its address */
    varlena, /* a slot, and the varlena it points to */
    dropped, /* not read: null */
};

/*
 * A schema laid out for the codec (TUPLE.md §6), as PostgreSQL's
 * TupleDesc caches attlen and attcacheoff: each attribute's width,
 * its kind, and off[k], where attribute k's entry starts in every
 * row, counted from the start of the fixed part. A run is several
 * attributes next to each other of one by-value kind, of 4 or 8
 * bytes: run_end[k] is where the run k is in ends, 0 if k is in
 * none, or too near its end to gain by it. Build one per
 * schema and reuse it; it borrows the schema, which must outlive
 * it. It converts implicitly from a schema, so a codec call handed
 * a bare schema builds one for that call. An attribute with no
 * type, or a typmod its type refuses, makes a desc every codec
 * call refuses with SM_ERR_INVALID.
 */
struct tup_desc_t {
    std::span<const attribute_t> schema;
    std::vector<int32_t> width; /* datum_width; -1 if variable */
    std::vector<attr_kind_t> kind;
    std::vector<uint32_t> run_end;
    std::vector<size_t>  off;   /* schema.size() + 1 offsets */
    size_t bad = SIZE_MAX;      /* first refused attribute, if any */
    bool varwidth = false;      /* an attribute of variable width */

    tup_desc_t() = default;
    tup_desc_t(std::span<const attribute_t> schema);
    tup_desc_t(const std::vector<attribute_t>& schema)
        : tup_desc_t(std::span<const attribute_t>(schema)) {}
};

/*
 * Replace tuple with datums, one per attribute of schema, in the
 * layout of TUPLE.md: a byval datum as its bytes inside datum_t;
 * a byref fixed-width datum as the bytes pointed to by datum_t;
 * a variable-width one as a varlena pointed to by datum_t, or one
 * of sm2's TOAST pointers, which is stored as it is; a
 * dropped attribute must be null. Fails with SM_ERR_INVALID on
 * wrong attribute count, invalid typmod, or malformed varlena,
 * and with SM_ERR_ROWTOOLONG on a tuple longer than
 * max_tup_len; either way tuple is left as it was.
 */
int tup_encode(const tup_desc_t& desc, std::span<const datum_t> datums,
               std::span<const bool> isnull, std::string& tuple);


/*
 * The length of the tuple tup_encode would make of datums and
 * isnull, in len, whatever it is: a length past max_tup_len is
 * given, not refused. null_len is how much of it the entries of
 * nulls take. It fails as tup_encode does otherwise.
 */
int tup_size(const tup_desc_t& desc, std::span<const datum_t> datums,
             std::span<const bool> isnull, size_t& len, size_t& null_len);

/*
 * One attribute of a tuple, by its position in schema, into val
 * and isnull: byval sets val to the scalar value; byref sets val
 * to a pointer into tuple (or schema's missing value), sharing the
 * tuple's memory lifetime. A null or dropped attribute sets isnull
 * to true. Its entry is at off[ordinal] (TUPLE.md §6), and only
 * what it touches is checked: the header, the bitmap, its entry and
 * its varlena.
 * Fails with SM_ERR_CORRUPT if those are malformed -- a flaw
 * elsewhere in the tuple is tup_deform's and tup_check's to find
 * -- or SM_ERR_INVALID if ordinal is past the schema.
 */
int tup_decode(const tup_desc_t& desc, std::string_view tuple, size_t ordinal,
               datum_t& val, bool& isnull);

/*
 * Deform the first n attributes of tuple into datums and isnull in
 * one pass, n the size of both, at most schema.size(). Every
 * attribute checks the whole tuple (TUPLE.md §8); fewer check only
 * what the pass reads, as tup_decode does.
 * Any by-reference datum_t points directly into tuple (or schema missing).
 */
int tup_deform(const tup_desc_t& desc, std::string_view tuple,
               std::span<datum_t> datums, std::span<bool> isnull);

/*
 * A tuple being read attribute by attribute (../ROWSTORE.md §6.8): its
 * header and null bitmap, parsed once by tup_read_begin, and
 * which attribute is next. It views the tuple and desc, so it
 * lasts as long as both.
 */
struct tup_reader_t {
    const tup_desc_t* desc  = nullptr;
    std::string_view  tuple;
    const char*       nulls = nullptr; /* the null bitmap, or none */
    size_t            natts = 0;       /* attributes the tuple has */
    size_t            fixed = 0;       /* where its fixed part starts */
    size_t            next  = 0;       /* the next attribute to read */
};

/*
 * Parse tuple's header and null bitmap under desc into r, which
 * is then at attribute 0. Checks only them, as tup_decode does.
 */
int tup_read_begin(const tup_desc_t& desc, std::string_view tuple,
                   tup_reader_t& r);

/*
 * Attributes r.next to n - 1 into datums and isnull at those
 * places, each indexed by attribute and at least n long, n at
 * most the schema's size; r is then at n, or stays where it is
 * if it is there already. Each attribute checks only what it
 * reads, its entry and its varlena, as tup_decode does; a
 * by-reference datum points into the tuple, as tup_deform's do.
 */
int tup_read(tup_reader_t& r, size_t n, std::span<datum_t> datums,
             std::span<bool> isnull);

/*
 * The attributes cols names, each below the schema's size, in
 * ascending order, into datums and isnull at those places, as
 * tup_read gives them. The others' places are left as they are, and
 * r.next is not moved. No attribute between them is looked at.
 */
int tup_read_cols(const tup_reader_t& r, std::span<const uint32_t> cols,
                  std::span<datum_t> datums, std::span<bool> isnull);

/*
 * Check that tuple is one tup_encode could have written under
 * schema: well formed (TUPLE.md §8), with an attribute for every
 * one in schema, none dropped that is not null, and zeros in the
 * entry of each null. Fails with
 * SM_ERR_INVALID, since the tuple is the caller's to fix.
 */
int tup_check(const tup_desc_t& desc, std::string_view tuple);

/*
 * A rel (../CLUSTER.md §2): one table's rows in one sm1 store,
 * under a 2-byte relid the caller chooses, each keyed by its
 * clustering key: the encoded columns of the table's primary key,
 * or, for a table without one, its _id, big-endian, a number from
 * the table's sequence that never changes. A row of a table with a
 * primary key has no _id (../ROWSTORE.md §2.2). A row's value is its
 * tuple alone.
 *
 * A row's key, as the calls below take and give it, is its sm1 key
 * less the relid: encode_key of its primary key's columns, or
 * id_key(_id). It is what an index entry names its row by.
 *
 * A rel works through one sm1 session, in that session's
 * transaction; sm2 keeps nothing across calls that a rollback
 * would have to undo.
 *
 * A tuple a rel hands out -- a row read, scanned, or replaced --
 * is the encoded tuple, for the caller to decode
 * with tup_decode or tup_deform under rel_schema, only the columns
 * it needs. It views sm1's memory and, as sm1's reads do, stays
 * valid until the next call on the rel's session.
 *
 * Errors from sm1 pass through untranslated, SM_ERR_UPDATED among
 * them (../ROWSTORE.md §8).
 */
struct rel_t;

/* A cursor over a rel's rows, in _id order, or a primary key's order. */
struct rel_scan_t;

/*
 * A relid no index takes, in every store: once a rel's _id index's
 * (../CLUSTER.md §3), which went with a keyed row's _id
 * (../ROWSTORE.md §2.2).
 */
constexpr uint16_t id_relid = 0xFFFE;

/*
 * The most bytes a primary key's encoding may take, so that every
 * index entry, which ends with it, keeps room for its own columns
 * (../CLUSTER.md §10).
 */
constexpr size_t max_pk_len = 1024;

/* The key of the row with _id id in a rel keyed by _id. */
std::string id_key(uint64_t id);

/*
 * A rel's primary key: its columns, each with the place of the
 * schema's attribute it is; both borrowed, as the schema is.
 * None, the default, keys the rel by _id.
 */
struct rel_key_t {
    std::span<const key_column_t> cols;
    std::span<const int32_t>      attnums;
};

/*
 * Open a rel over storeid through session: rows under relid, laid
 * out by schema -- borrowed, so the caller keeps it alive for the
 * rel's lifetime -- keyed by key, and each new _id drawn from the
 * sm1 sequence id_seq. Fails with SM_ERR_INVALID if an attribute's
 * type or typmod is not one sm2 can encode, or a key column is not
 * an attribute of its type.
 *
 * With toast_seq, an sm1 sequence of the rel's own, a row's long
 * datums are stored out of line (TOAST, below); with none, "", no
 * datum is, and a row past max_tup_len is refused.
 */
int rel_open(sm1::session_t* session, uint64_t storeid, uint16_t relid,
             std::span<const attribute_t> schema, const rel_key_t& key,
             std::string_view id_seq, std::string_view toast_seq,
             rel_t*& out);

/*
 * As rel_open, laid out by desc, a layout of the schema made once
 * for every open -- borrowed, so the caller keeps it alive for the
 * rel's lifetime -- where rel_open lays the schema out each time.
 */
int rel_open_desc(sm1::session_t* session, uint64_t storeid,
                  uint16_t relid, const tup_desc_t& desc,
                  const rel_key_t& key, std::string_view id_seq,
                  std::string_view toast_seq, rel_t*& out);

/* Close a rel from rel_open; nullptr is a no-op. */
void rel_close(rel_t* rel);

/* The schema a rel lays its rows out by. */
std::span<const attribute_t> rel_schema(const rel_t* rel);

/*
 * Name a rel's key columns (../LOCKMGR.md §1.13), attnums, 0-based,
 * borrowed: the columns of its unique indexes but the primary key.
 * An update of a chained rel that changes none of them, bit for bit,
 * keeps its key: sm1 writes it in NKU and flags it, and a KS lock
 * passes over it. None, the default: every update keeps its key.
 */
void rel_set_key_columns(rel_t* rel, std::span<const int32_t> attnums);

/* Whether a rel is keyed by a primary key, not by _id. */
bool rel_keyed(const rel_t* rel);

/*
 * Whether a rel's rows are a chained store's keys (sm1::mkstore,
 * ../ROWSTORE.md): read and written with sm1's chain_ calls, and
 * loaded into a stream declared chained (sm1::load_stream).
 */
bool rel_chained(const rel_t* rel);

/*
 * The key of the row with _id id and the values datums and isnull,
 * into key: id_key(id), or its primary key's columns encoded. A
 * null among them, or an encoding past max_pk_len, fails with
 * SM_ERR_INVALID or SM_ERR_KEYTOOLONG. A column out of line is
 * fetched to be encoded.
 */
int rel_row_key(rel_t* rel, uint64_t id, std::span<const datum_t> datums,
                std::span<const bool> isnull, std::string& key);

/*
 * The key of the row named by datums and isnull, the values of its
 * primary key's columns in the key's order, or in a rel keyed by
 * _id its _id alone, an int8 (../ROWSTORE.md §2.1), into key. A null,
 * a count that is not the key's, or an encoding past max_pk_len
 * fails with SM_ERR_INVALID or SM_ERR_KEYTOOLONG. A column out of
 * line is fetched to be encoded.
 */
int rel_key(rel_t* rel, std::span<const datum_t> datums,
            std::span<const bool> isnull, std::string& key);

/*
 * Insert a row: write tuple under its key, with a new _id drawn
 * from the rel's sequence. id, and key if wanted, are set only on
 * success. A tuple tup_check refuses fails before an _id is drawn;
 * one that fails later leaves its _id unused, as a PostgreSQL
 * sequence would. A key the rel has fails with sm1's SM_ERR_DUPKEY.
 */
int rel_insert(rel_t* rel, std::string_view tuple, uint64_t& id,
               std::string* key = nullptr);

/*
 * The entries to write with a new row: given the row's key, it adds
 * them to entries (idx_entry()) and returns 0, or -1.
 */
using row_entries_fn = std::function<int(std::string_view key,
                                         std::vector<sm1::put_t>& entries)>;

/*
 * Encode datums and isnull, then insert under a new _id. With
 * entries, of a chained rel only, the entries it gives are written
 * with the row, atomically (../INSERT_BATCH_PLAN.md).
 */
int rel_insert(rel_t* rel, std::span<const datum_t> datums,
               std::span<const bool> isnull, uint64_t& id,
               std::string* key = nullptr,
               const row_entries_fn* entries = nullptr);

/*
 * Draw an _id from a keyless rel's sequence, for a row rel_insert_at
 * is to insert: a caller that must write something of the row
 * before the row itself -- the entry of a unique index, to learn
 * of a duplicate first -- needs its _id early. An _id drawn and
 * never used is a gap, as a sequence leaves. A keyed rel's rows
 * have none: SM_ERR_INVALID.
 */
int rel_reserve(rel_t* rel, uint64_t& id);

/* Insert a row as rel_insert does, under an _id it is given. */
int rel_insert_at(rel_t* rel, uint64_t id, std::span<const datum_t> datums,
                  std::span<const bool> isnull, std::string* key = nullptr);

/*
 * rel_insert_at of a keyless row under an _id whose key may hold a
 * version already: the Column Store's row back in its delta store,
 * over the seal's tombstone (../COLSTORE.md §9). It reads the key's
 * newest version, as sm1::insert does, where rel_insert_at's writes
 * a key never written.
 */
int rel_reinsert_at(rel_t* rel, uint64_t id, std::span<const datum_t> datums,
                    std::span<const bool> isnull);

/*
 * rel_reinsert_at of a row that a move of sm's own takes into the
 * delta store, unchanged: the Column Store's elimination
 * (../COLSTORE.md §11.3). The row goes in as a moved-in version
 * (sm1::insert_moved_in), over the seal's tombstone or where no
 * version is, so a writer of it is judged by the row's own commit.
 * A datum too big goes out of line, as an insert's does.
 */
int rel_movein_at(rel_t* rel, uint64_t id, std::span<const datum_t> datums,
                  std::span<const bool> isnull);

/*
 * Put a tombstone of the transaction's own over the seal's tombstone
 * at key, for its own reads: the Column Store's delete of a row
 * whose snapshot is older than the seal (../COLSTORE.md §9). It goes
 * in as an insert does, in one write (sm1::insert_tombstone), and
 * touches no datum out of line.
 */
int rel_hide_sealed(rel_t* rel, std::string_view key);

/*
 * Read the row at key as the transaction sees it: 0 with tuple set,
 * and id if wanted, a keyless row's _id from its key or 0 for a
 * keyed row, 1 if there is none, -1 on error, as sm1::read.
 * The tuple views sm1 memory and is valid only until the next call
 * on this rel's session; any by-reference datum_t decoded from it
 * shares this lifetime.
 */
int rel_read(rel_t* rel, std::string_view key, std::string_view& tuple,
             uint64_t* id = nullptr);

/*
 * Read the row at key into a raw pin, as sm1::read into one: the
 * tuple, and the by-reference datum_t decoded from it, last until
 * the pin is emptied (../ROWSTORE.md §6.3).
 */
int rel_read(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
             std::string_view& tuple, uint64_t* id = nullptr);

/*
 * The row at key at its newest version, past the snapshot
 * (sm1::read_newest): 0 with its tuple in pin, committed or this
 * transaction's own; 1 gone; 2 written by another still running,
 * writer set; or -1. As a unique tree checks a key (../BTREEINDEX.md §7).
 */
int rel_read_newest(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
                    std::string_view& tuple, uint64_t& writer);

/*
 * The row at key at its newest version, if settled (sm1::read_settled):
 * 0 with its tuple in pin, 1 gone, 2 not settled, or -1. As vacuum
 * judges a tree's entry by its row (../BTREEINDEX.md §9).
 */
int rel_read_settled(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
                     std::string_view& tuple);

/*
 * rel_read into a raw pin of the rows at n keys, in one call
 * (../ROWSTORE.md): key i's tuple into pins[i] and tuples[i], rc[i]
 * 0, or rc[i] 1 if there is none. A chained store's are read by
 * sm1::chain_read_batch, through iter if given, a versioned store's
 * one by one. Returns 0, or -1 on an error.
 */
int rel_read_batch(rel_t* rel, const std::string_view* keys, size_t n,
                   sm1::rawpin_t** pins, std::string_view* tuples,
                   int* rc, sm1::batch_iter_t* iter = nullptr);

/*
 * Read the newest committed version of the row at key, as
 * sm1::read_latest does, for a READ COMMITTED writer that met
 * SM_ERR_UPDATED to check its filter against. The tuple views sm1
 * memory and is valid only until the next call on this session.
 */
int rel_read_latest(rel_t* rel, std::string_view key,
                    std::string_view& tuple, uint64_t* id = nullptr);

/* rel_read_latest into a pin, as rel_read into one. */
int rel_read_latest(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
                    std::string_view& tuple, uint64_t* id = nullptr);

/*
 * Lock the row at key in mode without writing it, as sm1::lock_row
 * does: SQL's SELECT ... FOR SHARE and FOR UPDATE, and what an
 * index build holds on a row while it adds the row's entry
 * (../INDEXBUILD.md §2). The row need not exist. as_read, as
 * sm1::lock_row's: a row the running statement read, which fails
 * with SM_ERR_SELFMODIFIED if the transaction changed it since.
 */
int rel_lock(rel_t* rel, std::string_view key, sm1::lockmode_t mode,
             bool as_read = false);

/*
 * As rel_lock, but never waiting, as sm1::trylock_row does: 0 with the
 * row locked, 1 with nothing taken if it would have waited, or -1.
 */
int rel_trylock(rel_t* rel, std::string_view key, sm1::lockmode_t mode,
                bool as_read = false);

/*
 * Replace the row at key, whose _id is id in a keyless rel, 0 in a
 * keyed one, with tuple, which must pass tup_check. A row whose
 * primary key the new values change moves (../CLUSTER.md §4): its
 * old key is erased, with a move's tombstone (../ROWSTORE.md §2.5),
 * and it is inserted under the new one; a key another row has fails
 * with SM_ERR_DUPKEY. moved_to, if wanted, is set to the row's key
 * after.
 *
 * The forms with pin hand back the tuple replaced, which the
 * caller maintaining indexes needs, pinned into pin, as sm1::update
 * pins it: valid until the pin is emptied, and on failure empty,
 * pin keeping what it held.
 */
int rel_update(rel_t* rel, std::string_view key, uint64_t id,
               std::string_view tuple, std::string* moved_to = nullptr);
int rel_update(rel_t* rel, std::string_view key, uint64_t id,
               std::string_view tuple, sm1::rawpin_t* pin,
               std::string_view& old, bool hold = false,
               std::string* moved_to = nullptr);

/* Encode datums and isnull, then replace the row at key. */
int rel_update(rel_t* rel, std::string_view key, uint64_t id,
               std::span<const datum_t> datums, std::span<const bool> isnull,
               std::string* moved_to = nullptr);
int rel_update(rel_t* rel, std::string_view key, uint64_t id,
               std::span<const datum_t> datums, std::span<const bool> isnull,
               sm1::rawpin_t* pin, std::string_view& old, bool hold = false,
               std::string* moved_to = nullptr);

/* Delete the row at key; with pin, its tuple pinned into it. */
int rel_delete(rel_t* rel, std::string_view key);
int rel_delete(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
               std::string_view& old, bool hold = false);

/*
 * rel_delete of a row the Column Store's seal moves into a row group
 * (../COLSTORE.md §10.1): its tombstone sealed (sm1::erase_sealed),
 * so a writer of the row is judged by the row's own commit. Its
 * tuple is pinned into pin, as rel_delete's; with hold, its datums
 * out of line are erased only by rel_release, so the seal reads them
 * first.
 */
int rel_seal(rel_t* rel, std::string_view key, sm1::rawpin_t* pin,
             std::string_view& old, bool hold = false);

/*
 * Put a row into a bulk load (sm1::load_open) of the rel's store,
 * as rel_insert would write it: encoded, a keyless one with a new
 * _id from the rel's sequence, into stream, which the caller gives
 * the rel's rows alone. A keyless rel's rows arrive in ascending
 * order of their keys. Nothing is in the store until the load is
 * closed, where a duplicate key fails with SM_ERR_DUPKEY.
 *
 * Returns 0; -1 on error; or 1, having drawn no _id and put
 * nothing, for a row a load does not take: one too long for a
 * tuple, one rel_insert would store a datum of out of line, and
 * one given a TOAST pointer. The caller ends the load and inserts
 * that row, and those after it, with rel_insert.
 */
int rel_load(rel_t* rel, sm1::loader_t* loader, size_t stream,
             std::span<const datum_t> datums, std::span<const bool> isnull,
             uint64_t& id, std::string* key = nullptr);

/*
 * Erase the datums out of line that the rel's writes with hold
 * kept (TOAST, below): those the old rows held and the new do not.
 * A caller that needs an old row's values after the write -- the
 * key of an index entry to remove -- writes with hold, fetches
 * them, and then calls this. Nothing held is no error.
 */
int rel_release(rel_t* rel);

/*
 * Forget the datums the rel's writes with hold kept, erasing none: the
 * write failed past the row, and its caller rolls back, which makes the
 * old rows' datums live again.
 */
void rel_forget(rel_t* rel);

/*
 * Leave a rel holding nothing of the transaction that used it: no
 * datum kept by a write, nothing in its scratch pin. It may then wait
 * for the next transaction of its session.
 */
void rel_idle(rel_t* rel);

/*
 * TOAST (../TOAST.md §2). A rel opened with a toast_seq keeps
 * a tuple to toast_threshold bytes where it can: the row's longest
 * variable-width datums are written to the store's TOAST relid,
 * 0xFFFF, in chunks, and the tuple holds a toast_ptr_t for each.
 * The row and its chunks are written in the caller's transaction,
 * the row first, so a write sm1 refuses has written no chunk.
 *
 * A tuple a rel hands out holds its pointers as they are, and
 * tup_decode gives one as the datum: varlena_is_toast tells, and
 * toast_fetch reads the value.
 *
 * What a write does with a pointer among its datums:
 *   - rel_insert reads the value and stores it again under a new
 *     id, since two rows never share one; the pointer must be of
 *     this rel's store, or it fails with SM_ERR_INVALID.
 *   - rel_update keeps it, writing nothing, if it is the pointer
 *     the row holds for that attribute, as an update that leaves
 *     the column alone gives it back. Any other fails with
 *     SM_ERR_INVALID, after the row is written: the caller rolls
 *     back, as after any write that fails past its first step.
 * A datum the row no longer holds has its chunks erased, by
 * rel_update and rel_delete; or, when they are called with hold,
 * by the rel_release that follows.
 *
 * The old tuple rel_update and rel_delete hand back is pinned
 * into the caller's ref, whether or not the rel moves datums out
 * of line: the erasing of its datums reads it there.
 */

/*
 * Read the datum the TOAST pointer ptr names, a varlena as
 * tup_decode gives it, into out: the datum's bytes, with no
 * varlena header. It reads as the session's transaction sees the
 * store, so a pointer is to be fetched in the statement that read
 * it: a later one may find the row changed and the datum erased.
 * A datum newer than the snapshot, of a row read at its newest
 * version (rel_read_latest), is read too, erased since or not.
 * Fails with SM_ERR_INVALID if ptr is not a pointer of this rel's
 * store, SM_ERR_NOTFOUND if the datum is not there, and
 * SM_ERR_CORRUPT if only part of it is.
 */
int toast_fetch(rel_t* rel, std::string_view ptr, std::string& out);

/*
 * toast_fetch of a pointer in a settled row, with no transaction: the
 * btree reaper's (../BTREEINDEX.md §9).
 */
int toast_fetch_settled(rel_t* rel, std::string_view ptr, std::string& out);

/*
 * Read the datum the TOAST pointer ptr names as the rel overload
 * does, with no rel: the pointer names its store, and a store's
 * datums out of line are under its TOAST relid, 0xFFFF, whatever
 * table it holds. Fails with SM_ERR_INVALID if ptr is not one of
 * sm2's pointers.
 */
int toast_fetch(sm1::session_t* session, std::string_view ptr,
                std::string& out);

/*
 * Open a cursor over the rows with _id from first to last, both
 * included, in _id order, forward only, of a rel without a primary
 * key; its view is fixed now, as sm1::scan's is. A keyed rel's rows
 * have no _id, and are scanned in key order (idx_scan_rows):
 * SM_ERR_INVALID.
 */
int rel_scan(rel_t* rel, uint64_t first, uint64_t last, rel_scan_t*& out);

/*
 * The next row: 0 with id, a keyless row's _id or 0 for a keyed
 * row, and tuple set, valid until the next call on this cursor; 1
 * at the end; -1 on error.
 */
int rel_scannxt(rel_scan_t* scan, uint64_t& id, std::string_view& tuple);

/* The key of the row rel_scannxt last gave, valid as its tuple is. */
std::string_view rel_scan_key(const rel_scan_t* scan);

/*
 * Move the cursor forward to _id id, so the next rel_scannxt
 * returns from it on; moving back fails, as sm1::scan_seek.
 */
int rel_scan_seek(rel_scan_t* scan, uint64_t id);

/*
 * Move a cursor in key order -- idx_scan_rows', or rel_scan's of a
 * rel keyed by _id -- forward to key, a key in the rel past its
 * relid, so the next rel_scannxt returns the first row from it on;
 * moving back fails, as sm1::scan_seek.
 */
int rel_scan_seek_key(rel_scan_t* scan, std::string_view key);

/* Close a cursor from rel_scan; nullptr is a no-op. */
void rel_scanend(rel_scan_t* scan);

/* Whether a rollback closed the cursor, as sm1::scan_rolled_back. */
bool rel_scan_rolled_back(const rel_scan_t* scan);

/*
 * Estimate the bytes of the rel under relid in storeid, a heap's
 * or an index's alike: in disk, those in sorted files, and in
 * mem, those in memtables, as sm1::approxsize() reports them and
 * with its caveats. With old, a chained store's older versions in
 * files too, which belong to its row rel alone
 * (sm1::chain_approxsize); those in memtables are counted under the
 * row's relid, old or not. With raw, *raw is disk before
 * compression, as sm1::approxsize() gives it. Needs no open rel and
 * no transaction.
 */
int relid_size(sm1::session_t* session, uint64_t storeid, uint16_t relid,
               uint64_t& disk, uint64_t& mem, bool old = false,
               uint64_t* raw = nullptr);

/*
 * The keys at fractions fs of the rel's bytes, each in [0, 1), in
 * ascending order, into keys, one for each (../ROWSTORE.md §2.6): a
 * key k past the relid, in the rel's key order, below which about f
 * of the rel's bytes lie, as sm1::approxsize() estimates them, disk
 * and memtables together, with its caveats. A key is a position, the
 * bound of a range to read, and no row need have it; nondecreasing
 * as fs is. Found by bisecting the rel's key range, each half
 * weighed by its own estimate, until a range holds no more than
 * sm1's estimates resolve, a data block or so; no row is read.
 */
int rel_keys_at(rel_t* rel, std::span<const double> fs,
                std::vector<std::string>& keys);

/*
 * The bytes of the rel's keys from lo up to hi, or with no hi to the
 * rel's end, keys past the relid, into out: sm1::approxsize()'s
 * estimate, disk and memtables together, as rel_keys_at weighs them.
 */
int rel_range_size(rel_t* rel, std::string_view lo, const std::string* hi,
                   uint64_t& out);

/*
 * An index rel (../ROWSTORE.md §8, ../CLUSTER.md §3): a table's
 * index entries in the table's sm1 store, under the index's 2-byte
 * relid, keyed by the encoded key columns it is opened with. An
 * entry's key is
 *
 *   relid | encode_key(key columns) [ | row key ]
 *
 * with the key of its row in the table's rel always in a
 * non-unique index, and in a unique one only for an entry whose
 * key has a null column (../INDEXBUILD.md §2), so nulls stay
 * distinct and a unique key without one is sm1's uniqueness unit:
 * a duplicate fails with sm1's SM_ERR_DUPKEY. A key's columns past
 * their budget are cut, at key_budget of the longest row key, and
 * a unique index's key is never cut (../LSMINDEX.md §2.4). An
 * entry's value is a tuple, idx_value_schema's: whether the key
 * was cut, bool; the INCLUDE columns; and the row's key, bytea.
 *
 * A table's primary key is an index too (idx_open_primary), with
 * no entries of its own: the rel's rows are keyed by it, and are
 * its entries.
 *
 * As for a rel, every call is one sm1 call in the session's
 * transaction, sm1's errors pass through, and what a scan hands
 * out views sm1's memory until the next call on the session.
 */
struct index_t;

/* A cursor over an index's entries, in key order. */
struct index_scan_t;

/*
 * A scan bound: the values of the index's first columns -- one
 * or more, nulls allowed -- and whether an entry equal to them in
 * those columns is inside the bound. Bounds are in the index's own
 * order, after each column's direction and null ordering: for a
 * descending column, "x > 5" is an upper bound.
 */
struct bound_t {
    std::span<const datum_t> prefix;
    std::span<const bool>  isnull;    /* one per prefix value */
    bool                   inclusive;
};

/*
 * An index entry's value laid out: cut, the INCLUDE columns, then
 * the row's key, as a bytea (../ROWSTORE.md §2.2), and the desc over
 * it, whose bad is past the cut flag if an INCLUDE column cannot be
 * laid out. Made once, it serves every open of the index
 * (idx_open_layout); never copied, as desc views value.
 */
struct idx_layout_t {
    std::vector<attribute_t> value;
    tup_desc_t               desc; /* over value */

    explicit idx_layout_t(std::span<const attribute_t> include);
    idx_layout_t(const idx_layout_t&) = delete;
    idx_layout_t& operator=(const idx_layout_t&) = delete;
};

/*
 * Open an index over storeid through session, under relid, keyed
 * by key -- borrowed, as a rel's schema is -- unique or not, with
 * the INCLUDE columns include, also borrowed, of a table whose rel
 * is keyed by a primary key or not, as keyed says.
 */
int idx_open(sm1::session_t* session, uint64_t storeid, uint16_t relid,
             std::span<const key_column_t> key, bool unique,
             std::span<const attribute_t> include, bool keyed,
             index_t*& out, bool tree = false);

/*
 * Open rel's primary key as an index: its entries are the rel's
 * rows, its key their key, and an entry's INCLUDE columns, include,
 * are the row's attributes at include_attnums; both borrowed. It
 * is unique, and is only read: by idx_find, idx_find_latest and a
 * scan. rel must be keyed by a primary key, and outlive the index.
 */
int idx_open_primary(rel_t* rel, std::span<const attribute_t> include,
                     std::span<const int32_t> include_attnums, index_t*& out);

/*
 * As idx_open and idx_open_primary, the entries' value laid out by
 * layout, made once for every open -- borrowed, so the caller keeps
 * it alive for the index's lifetime.
 */
int idx_open_layout(sm1::session_t* session, uint64_t storeid,
                    uint16_t relid, std::span<const key_column_t> key,
                    bool unique, const idx_layout_t& layout, bool keyed,
                    index_t*& out, bool tree = false);
int idx_open_primary_layout(rel_t* rel, const idx_layout_t& layout,
                            std::span<const int32_t> include_attnums,
                            index_t*& out);

/* Close an index from idx_open; nullptr is a no-op. */
void idx_close(index_t* index);

/*
 * A tree (../BTREEINDEX.md), opened with tree set: its entries are a
 * B+tree of its own pages under its relid, written outside every
 * transaction and never versioned. An entry is its key alone,
 * always ending with its row's key, unique index or not, and holds
 * no INCLUDE column; the row decides whether it is live. So:
 *
 *   - idx_insert of an entry already there is no change, and
 *     idx_delete removes nothing: the entry stays, dead once its
 *     row no longer has its key, until vacuum;
 *   - a scan hands out every entry in its range, dead or not, the
 *     INCLUDE columns null: the caller reads each row and keeps
 *     it only if it still has the entry's key (idx_entry_key);
 *   - idx_find and idx_find_latest refuse it, and a unique tree's
 *     key is inserted by idx_insert_unique.
 */

/*
 * Add a unique tree's entry for the row with key row, as idx_insert,
 * unless another entry of its key conflicts (../BTREEINDEX.md §7): check
 * (row, entry key) judges each other entry of the key by its row, 0
 * none, 1 a duplicate, with SM_ERR_DUPKEY set, 2 a writer to wait
 * for, -1 an error. Returns 0; 2, every latch let go, for the caller
 * to wait as check found and call again; -1. A key with a null
 * column is no other's, and is checked against none.
 */
int idx_insert_unique(index_t* index, std::span<const datum_t> key,
                      std::span<const bool> key_isnull, std::string_view row,
                      std::span<const datum_t> include,
                      std::span<const bool> include_isnull,
                      const std::function<int(std::string_view,
                                              std::string_view)>& check);

/*
 * The sequence a database's trees take their page ids from, made with
 * its catalog. The name is sm3's own, so no user can make or drop it.
 */
inline constexpr const char* tree_page_seq = "sm3.tree_page";

/* Make an index's tree, empty, its relid's pages before it dropped. */
int idx_create(index_t* index);

/* Make the tree under relid in storeid, empty, as idx_create does. */
int idx_create_tree(sm1::session_t* session, uint64_t storeid,
                    uint16_t relid);

/* The bytes of the tree under relid in storeid, as relid_size gives them. */
int idx_tree_size(sm1::session_t* session, uint64_t storeid, uint16_t relid,
                  uint64_t& disk, uint64_t& mem);

/* Remove every page of the tree under relid in storeid. */
int idx_drop_tree(sm1::session_t* session, uint64_t storeid, uint16_t relid);

/*
 * Remove every entry under relid in storeid, of an index that is no tree,
 * with sm1::keys_drop and by its rules: from an sm1::on_commit function.
 */
int idx_drop_entries(sm1::session_t* session, uint64_t storeid,
                     uint16_t relid);

/* Whether index is a tree. */
bool idx_is_tree(const index_t* index);

/*
 * Remove a tree's dead entries (../BTREEINDEX.md §9): dead(row, key), given
 * an entry's row key and its whole key, is 1 to remove it, 0 to keep
 * it, 2 to keep it as settled and live -- its row's newest version
 * committed at or below the GC watermark with the entry's key -- or -1
 * to stop with its error. It is asked under the entry's leaf's latch,
 * which an insert of the entry waits for. Only an entry in doubt is
 * asked of (../BTREEINDEX.md §9). A leaf left with none in doubt is set all visible,
 * and skipped by the next. removed counts them; an index not a tree
 * has none. An interrupt that stops the caller's work (sm_should_stop())
 * ends it between two leaves, with SM_ERR_INTERRUPTED.
 */
int idx_vacuum(index_t* index,
               const std::function<int(std::string_view, std::string_view)>& dead,
               size_t& removed);

/*
 * Told of a tree's leaf not all visible, with no latch held, by the
 * reader or writer that finds it (../BTREEINDEX.md §9). It does not fail.
 */
using leaf_note_fn = void (*)(void* ctx, uint64_t storeid, uint16_t relid,
                              uint64_t pageid);

/* Give index's tree fn to call, with ctx, for such a leaf. */
void idx_set_leaf_note(index_t* index, leaf_note_fn fn, void* ctx);

/*
 * idx_vacuum of one leaf of a tree, page pageid: 0, doubt set if an
 * entry is left in doubt; 1 if the page is no longer a leaf; or -1.
 * The btree reaper's (../BTREEINDEX.md §9). removed counts the entries gone.
 */
int idx_reap_leaf(index_t* index, uint64_t pageid,
                   const std::function<int(std::string_view, std::string_view)>& dead,
                   size_t& removed, bool& doubt);

/*
 * The key the entry of the row with key row, whose index key
 * columns are key, has in index: to tell whether a tree's entry is
 * still its row's (idx_scan_entry_key).
 */
int idx_entry_key(const index_t* index, std::span<const datum_t> key,
                  std::span<const bool> key_isnull, std::string_view row,
                  std::string& out);

/*
 * The schema of an entry's value: cut, the INCLUDE columns, then the
 * row's key, as a bytea (../ROWSTORE.md §2.2).
 */
std::span<const attribute_t> idx_value_schema(const index_t* index);

/*
 * The key and value that idx_insert would give sm1 for a non-unique
 * LSM index, in out, writing nothing: to write with a new row
 * (rel_insert()). SM_ERR_INVALID for any other index.
 */
int idx_entry(index_t* index, std::span<const datum_t> key,
              std::span<const bool> key_isnull, std::string_view row,
              std::span<const datum_t> include,
              std::span<const bool> include_isnull, sm1::put_t& out);

/*
 * Add the entry for the row with key row: its key columns' datums
 * key and its INCLUDE columns' include. A key too
 * long for sm1 is cut to fit and marked cut, for the caller to
 * recheck against the row. In a unique index it fails with
 * SM_ERR_KEYTOOLONG instead, and a key already present fails with
 * sm1's SM_ERR_DUPKEY.
 */
int idx_insert(index_t* index, std::span<const datum_t> key,
               std::span<const bool> key_isnull, std::string_view row,
               std::span<const datum_t> include,
               std::span<const bool> include_isnull);

/*
 * The row that has key in a unique index, as the transaction's
 * snapshot shows: 0 with its _id, a keyless row's or 0 for a keyed
 * row's, and its key if wanted, 1 if none
 * has, or -1. It locks nothing and waits for no one. So a row put
 * under the key since the snapshot, committed or not, is not
 * found: a caller that must know inserts the entry (idx_insert),
 * which sm1 checks against the newest version and waits for. A key
 * with a NULL column is no other row's, and is 1 at once.
 */
int idx_find(index_t* index, std::span<const datum_t> key,
             std::span<const bool> key_isnull, uint64_t& id,
             std::string* row = nullptr);

/*
 * The row that has key in a unique index now, past the snapshot:
 * its newest committed version, at READ COMMITTED, the one level
 * with such a read (sm1::read_latest). sm1 gives it only under a
 * lock on the key, so this takes one, shared, waiting as sm1::lock_row
 * does. The lock is held as any is, to the end of the transaction
 * or a rollback to a savepoint set before it; a caller that only
 * wanted to look sets one first and rolls back, so that it does
 * not go on holding a key it has no row under. Returns as
 * idx_find.
 */
int idx_find_latest(index_t* index, std::span<const datum_t> key,
                    std::span<const bool> key_isnull, uint64_t& id,
                    std::string* row = nullptr);

/*
 * Put the entry for the row with key row into a bulk load of the
 * index's store, as idx_insert would write it, into
 * stream, which the caller gives this index's entries alone and
 * did not declare ascending; a tree's, into the entries stream of
 * sm2::idx_load_tree. A key already in the load fails with
 * SM_ERR_DUPKEY, when the load is closed, or for a tree when it is
 * built.
 */
int idx_load(index_t* index, sm1::loader_t* loader, size_t stream,
             std::span<const datum_t> key, std::span<const bool> key_isnull,
             std::string_view row, std::span<const datum_t> include,
             std::span<const bool> include_isnull);

/*
 * A tree built whole by a bulk load into an empty table
 * (../BTREELOAD_PLAN.md):
 * 1. sm2::idx_load_tree makes the tree empty, and declares its two
 *    streams: its entries, sorted for it, and its pages.
 * 2. sm2::idx_load puts each entry.
 * 3. sm2::idx_load_build builds the tree from its sorted entries,
 *    before sm1::load_close, its pages to the page stream.
 * 4. sm2::idx_load_root writes page 0, after sm1::load_close puts
 *    the pages in the store.
 * Every entry is in doubt, as an insert's is. Each returns 0, or -1;
 * a duplicate of a unique tree fails idx_load_build with
 * SM_ERR_DUPKEY.
 */
int idx_load_tree(index_t* index, sm1::loader_t* loader, size_t& entries,
                  size_t& pages);
int idx_load_build(index_t* index, sm1::loader_t* loader, size_t entries,
                   size_t pages);
int idx_load_root(index_t* index);

/*
 * Remove the entry idx_insert added for key and the row with key
 * row. At read committed an entry committed after the
 * transaction began is removed all the same: where sm1 answers
 * SM_ERR_UPDATED, this reads the entry's newest version and
 * repeats the erase, an entry having no filter to re-check
 * (../ROWSTORE.md §8).
 */
int idx_delete(index_t* index, std::span<const datum_t> key,
               std::span<const bool> key_isnull, std::string_view row);

/*
 * Open a cursor over the entries between lo and hi, either of
 * which may be nullptr for no bound, in key order, forward only.
 * A bound too long to encode is cut, which can only widen the
 * scan: widened is then set, and the caller rechecks what it gets.
 */
int idx_scan(index_t* index, const bound_t* lo, const bound_t* hi,
               index_scan_t*& out, bool* widened = nullptr);

/*
 * Open a cursor over the rows of a primary key index (idx_open_primary)
 * between lo and hi, as idx_scan takes them, in key order: the rows
 * themselves, which rel_scannxt hands out with no _id, 0, and
 * rel_scan_key their key. It seeks no _id (rel_scan_seek fails).
 */
int idx_scan_rows(index_t* index, const bound_t* lo, const bound_t* hi,
                  rel_scan_t*& out, bool* widened = nullptr);

/*
 * The next entry: 0 with its row's _id, a keyless row's or 0 for a
 * keyed row's, whether its key was cut,
 * and its value tuple, to decode under idx_value_schema, set; 1 at
 * the end; -1 on error.
 */
int idx_scannxt(index_scan_t* scan, uint64_t& id, bool& cut,
                std::string_view& value);

/*
 * The key of the row of the entry idx_scannxt last returned, valid
 * until the next call on the cursor. An LSM Index's entry gives it
 * at the first ask: an entry it cannot decode gives an empty key,
 * with the error set (SM_ERR_CORRUPT).
 */
std::string_view idx_scan_row(const index_scan_t* scan);

/*
 * Move the cursor forward to the first entry at or after lo, a
 * lower bound as idx_scan takes. It fails with SM_ERR_INVALID, and the
 * cursor stays where it is, if
 * - lo is before the cursor's start or its last seek's lo;
 * - lo is not past the last entry idx_scannxt returned: an inclusive lo
 *   that equals its columns is not;
 * - idx_scannxt has returned 1, the end.
 * On an LSM Index's cursor that a rollback or the transaction's end
 * closed, each seek fails with SM_ERR_SCANCLOSED.
 * A lo cut to fit gives entries before it too: widened is then set, as
 * idx_scan's is, and the caller rechecks what it gets.
 */
int idx_scan_seek(index_scan_t* scan, const bound_t& lo,
                  bool* widened = nullptr);

/*
 * The key columns of the entry idx_scannxt last returned, one
 * datum and null flag per column, as idx_scan takes them: 0; 1 if
 * the key does not give them back -- it was cut, a column's key
 * keeps no datum (key_decodable), or a float is -0 -- and the row has them;
 * -1 on
 * error. A by-reference datum is valid until the next call on the
 * cursor.
 */
int idx_scan_key(index_scan_t* scan, std::span<datum_t> values,
                 std::span<bool> isnull);

/*
 * The key columns of an entry of index whose whole key is key, cut or
 * not, as idx_scan_key gives them: 0; 1 if the key does not give them
 * back; -1 on error. A by-reference datum points into datums, valid
 * until it is used again.
 */
int idx_entry_cols(const index_t* index, std::string_view key, bool cut,
                   std::vector<std::optional<std::string>>& datums,
                   std::span<datum_t> values, std::span<bool> isnull);

/* Whether index's key columns decode from its entries' keys. */
bool idx_decodable(const index_t* index);

/*
 * Whether the leaf of the entry a tree's cursor last gave
 * (idx_scan_entry) was all visible as the cursor read it: every entry
 * on it seen by every snapshot, so its row need not be read
 * (../BTREEINDEX.md §8). false for a cursor not a tree's.
 */
bool idx_scan_visible(const index_scan_t* scan);

/* Close a cursor from idx_scan; nullptr is a no-op. */
void idx_scanend(index_scan_t* scan);

/*
 * A tree's next entry, as idx_scannxt without its value: 0 with its
 * row's _id, whether its key was cut, and its row's key, valid until
 * the cursor copies its next leaf or is aimed again (idx_scan_held);
 * 1 at the end; -1 on error.
 */
int idx_scan_entry(index_scan_t* scan, uint64_t& id, bool& cut,
                   std::string_view& row);

/*
 * The entries a tree's cursor holds past the last it gave
 * (idx_scan_entry), copied from one leaf: while more than 0, the next
 * idx_scan_entry gives one of them, and the rows and keys
 * (idx_scan_entry_key) it gave since it copied that leaf stay valid.
 * 0 for a cursor not a tree's.
 */
size_t idx_scan_held(const index_scan_t* scan);

/*
 * Aim a tree's cursor at the entries between lo and hi, as idx_scan
 * takes them, as if opened anew: an IN list's next probe, with no
 * cursor made for it. SM_ERR_INVALID on a cursor not a tree's.
 */
int idx_scan_rebound(index_scan_t* scan, const bound_t* lo,
                     const bound_t* hi, bool* widened = nullptr);

/*
 * The whole key of the entry a tree's cursor last gave, valid as its
 * row's key is (idx_scan_entry): as idx_entry_key makes it.
 */
std::string_view idx_scan_entry_key(const index_scan_t* scan);

/*
 * Decode a key encode_key made under cols into one datum per
 * column, std::nullopt for a null; the whole key must be used.
 */
int decode_key(std::span<const key_column_t> cols, std::string_view key,
               std::vector<std::optional<std::string>>& datums);

/*
 * Decode the columns at the front of key as decode_key does,
 * advancing key past them; what follows them is left. With room,
 * a variable-width column's datum follows varlena_room bytes left
 * for its header, for varlena_in_room.
 */
int decode_key_front(std::span<const key_column_t> cols,
                     std::string_view& key,
                     std::vector<std::optional<std::string>>& datums,
                     bool room = false);

/*
 * Whether keys under cols decode: every column's type has a
 * key_decode, and no text column is under a non-deterministic
 * collation, whose key keeps no datum (TYPE.md §3.5).
 */
bool key_decodable(std::span<const key_column_t> cols);

/*
 * The catalog key-value store (../CATALOG.md §3.1): the level
 * above's catalog, kept as sm1's store 0 under sm1::upper_prefix.
 * Every call is one sm1 call in the session's transaction, so the
 * catalog is transactional with the DDL that writes it; sm1's
 * errors pass through as they are. Keys and values are the
 * caller's; the prefix is added and stripped here.
 */
struct catkv_t;

/* A cursor over the catalog's keys under a prefix, in key order. */
struct catkv_scan_t;

/* Open the catalog of session's database; it always exists. */
int catkv_open(sm1::session_t* session, catkv_t*& out);

/* Close a catalog handle; nullptr is a no-op. */
void catkv_close(catkv_t* kv);

/*
 * Read key: 0 with value set, 1 if there is none, -1 on error.
 * value views sm1 memory, valid until the next call on the
 * session.
 */
int catkv_get(catkv_t* kv, std::string_view key, std::string_view& value);

/*
 * Read key's newest committed version, as sm1::read_latest does:
 * at READ COMMITTED only, under a lock already held on key, and
 * returning as catkv_get does. Under an exclusive lock it lets
 * the next write of key through.
 */
int catkv_get_latest(catkv_t* kv, std::string_view key,
                     std::string_view& value);

/* Add key; one already there fails with SM_ERR_DUPKEY. */
int catkv_insert(catkv_t* kv, std::string_view key, std::string_view value);

/* Replace key's value; a missing key fails with SM_ERR_NOTFOUND. */
int catkv_update(catkv_t* kv, std::string_view key, std::string_view value);

/* Remove key; a missing one fails with SM_ERR_NOTFOUND. */
int catkv_erase(catkv_t* kv, std::string_view key);

/* Lock key shared or exclusive, to the end of the transaction. */
int catkv_lock(catkv_t* kv, std::string_view key, sm1::lockmode_t mode);

/*
 * As catkv_lock, but never waiting (sm1::trylock_row): 0 with key
 * locked; 1, with nothing taken, if another transaction holds it in a
 * mode that conflicts or has written it and not yet ended; or -1.
 */
int catkv_trylock(catkv_t* kv, std::string_view key, sm1::lockmode_t mode);

/* Open a cursor over every key that begins with prefix. */
int catkv_scan(catkv_t* kv, std::string_view prefix, catkv_scan_t*& out);

/*
 * The next key and value: 0 with them, 1 at the end, -1 on error.
 * Both view sm1 memory, valid until the next call on the cursor.
 */
int catkv_scannxt(catkv_scan_t* scan, std::string_view& key,
                  std::string_view& value);

/* Close a cursor; nullptr is a no-op. */
void catkv_scanend(catkv_scan_t* scan);

/*
 * The compiler flags this level was built with, its Makefile's
 * OPTFLAGS: "-O3", or "-O3 -DNDEBUG" for digres's release build.
 */
const char* build_flags();

/*
 * The Column Store's column group, a CG (../COLSTORE.md §5, §6):
 * one column's chunk of one row group, which the store keeps as one
 * immutable file. The chunk is ty's (ty_chunk.h): ty builds, checks
 * and reads the bytes, and says what each of these types holds. sm2
 * gives it what a column of a type adds: its keys and its
 * collation's version. sm1 stores the files (../COLSTORE.md §4.5).
 */

/*
 * One value for a CG (ty_chunk_value_t): a datum's bytes as
 * sm2::datum_bytes gives them, or null. An annexed value's datum is
 * its annex pointer, ty's external pointer, and the caller gives its
 * key and hash (cg_annex_key).
 */
using cg_value_t = ty_chunk_value_t;
/* A CG's zonemap; its min and max are type_t::key_encode's keys. */
using cg_stats_t = ty_chunk_stats_t;
/* What cg_build makes of one column of a row group. */
using cg_built_t = ty_chunk_built_t;
/* A CG file, read and decoded. */
using cg_t = ty_chunk_t;
/* A CG's values as arrays, valid until cg_close. */
using cg_vec_t = ty_chunk_vec_t;
/* Bounds on one column (../COLSTORE.md §12); values are key bytes. */
using cg_bound_t = ty_chunk_bound_t;

/* Min and max are cut to this many bytes (§6.1). */
constexpr size_t cg_minmax_max = TY_CHUNK_MINMAX_MAX;

/* The column a CG holds. */
struct cg_column_t {
    const type_t*      type;
    int32_t            typmod;
    const collation_t* collation; /* text, varchar; nullptr: bytes */
};

/*
 * The key of an annexed value of col, from the value's bytes with no
 * varlena header: key, cut to cg_minmax_max bytes, and hash, of the
 * whole key, for its cg_value_t. Returns 0, or -1 with the error set.
 */
int cg_annex_key(const cg_column_t& col, std::string_view value,
                 std::string& key, uint64_t& hash);

/*
 * Append st's bytes to out, for the RG key (§4.4). Returns 0, or -1
 * with the error set.
 */
int cg_stats_encode(const cg_stats_t& st, std::string& out);

/*
 * Read a cg_stats_encode's bytes from the front of in, advancing
 * past them. Returns 0, or -1 with SM_ERR_CORRUPT.
 */
int cg_stats_decode(std::string_view& in, cg_stats_t& st);

/*
 * Build a CG of values of col, in row order (ty_chunk_build). A TOAST
 * pointer that is not an annex pointer is SM_ERR_INVALID. Returns 0,
 * or -1 with the error set.
 */
int cg_build(const cg_column_t& col, std::span<const cg_value_t> values,
             cg_built_t& out);

/*
 * Check and decode a CG file of a column of type, into arrays. Returns 0
 * with the CG in out, or -1 with SM_ERR_CORRUPT for a bad file, its
 * CRC32C included.
 */
int cg_open(std::string_view file, const type_t* type, cg_t*& out);

/* Free a CG from cg_open; nullptr is a no-op. */
void cg_close(cg_t* cg);

/* The number of rows of a CG. */
uint32_t cg_rows(const cg_t* cg);

/* A CG's arrays. */
void cg_vec(const cg_t* cg, cg_vec_t& out);

/*
 * Row i of a CG: 0 with datum viewing the value, or its annex
 * pointer, valid until cg_close; 1 if it is null.
 */
int cg_get(const cg_t* cg, uint32_t i, std::string_view& datum);

/* A run of a dictionary's codes: lo <= code < hi. */
struct cg_code_range_t {
    uint32_t lo;
    uint32_t hi;
};

/*
 * The codes of a dictionary CG whose values meet b, into ranges: sorted,
 * apart and not touching. The dictionary is in key order, so a value's
 * place is a search by key, and the values of one key, such as 'a' and
 * 'A' under a case-insensitive collation, are one run
 * (../COLSTORE.md §5.2). st is the CG's statistics: keys written under
 * another version of the collation's order may sort otherwise, so the
 * dictionary is not searched then. Returns 1 with the ranges, none if
 * no value meets b; 0 if it cannot say, a CG with no dictionary, keys
 * of another version, or b with IS NULL, and the caller tests each row;
 * or -1 with the error set.
 */
int cg_code_ranges(const cg_column_t& col, const cg_stats_t& st,
                   const cg_t* cg, const cg_bound_t& b,
                   std::vector<cg_code_range_t>& out);

/*
 * Whether a CG with these statistics and this filter may hold a
 * row that meets b (../COLSTORE.md §6.2): false means no row can,
 * and the scan skips it.
 */
bool cg_may_match(const cg_column_t& col, const cg_stats_t& st,
                  std::string_view filter, const cg_bound_t& b);

} // namespace sm2

#endif /* SM2_H */
