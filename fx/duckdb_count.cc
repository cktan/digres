/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#include "duckdb_count.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <stdexcept>

#include "duckdb.h"
#include "duckdb_v2.h"
#include "ty_vec.h"

namespace {

struct source_t {
  fx_read_int4_fn read;
  void *arg;
  duckdb_connection conn;
  std::exception_ptr error{};
  fx_int4_batch_t batch;
  uint32_t offset = 0;
  duckdb_arrow_converted_schema schemas[2]{};

  /* Release the schema views after DuckDB finishes this input. */
  ~source_t() {
    for (auto &schema : schemas)
      duckdb_destroy_arrow_converted_schema(&schema);
  }
};

/* The table function runs on the thread that drives the query. */
thread_local source_t *source;

struct source_scope_t {
  source_t *previous;

  /* Bind the source for this execution. */
  explicit source_scope_t(source_t &input) : previous(source) {
    source = &input;
  }

  /* Drop the binding before the input goes out of scope. */
  ~source_scope_t() { source = previous; }
};

struct config_t {
  duckdb_config handle = nullptr;
  /* Free the instance settings after opening DuckDB. */
  ~config_t() { duckdb_destroy_config(&handle); }
};

struct database_t {
  duckdb_database handle = nullptr;
  /* Close the private in-memory catalog. */
  ~database_t() { duckdb_close(&handle); }
};

struct connection_t {
  duckdb_connection handle = nullptr;
  /* Disconnect the session from DuckDB. */
  ~connection_t() { duckdb_disconnect(&handle); }
};

struct table_function_t {
  duckdb_table_function handle = duckdb_create_table_function();
  /* Release the local handle after registration. */
  ~table_function_t() { duckdb_destroy_table_function(&handle); }
};

struct statement_t {
  duckdb_prepared_statement handle = nullptr;
  /* Release the prepared count statement. */
  ~statement_t() { duckdb_destroy_prepare(&handle); }
};

struct result_t {
  duckdb_result handle = {};
  /* Release the result or its error. */
  ~result_t() { duckdb_destroy_result(&handle); }
};

/* Bind the projected integer column of the sm batch source. */
void bind(duckdb_bind_info info) {
  duckdb_logical_type type = duckdb_create_logical_type(DUCKDB_TYPE_INTEGER);
  duckdb_bind_add_result_column(info, "value", type);
  duckdb_destroy_logical_type(&type);
}

/* Keep every call into sm on the digres session's thread. */
void init(duckdb_init_info info) { duckdb_init_set_max_threads(info, 1); }

struct chunk_t {
  duckdb_data_chunk handle = nullptr;
  /* Release the import's reference after handing it to DuckDB. */
  ~chunk_t() { duckdb_destroy_data_chunk(&handle); }
};

struct selection_t {
  duckdb_selection_vector handle = nullptr;
  /* Release the temporary list of live row positions. */
  ~selection_t() { duckdb_destroy_selection_vector(handle); }
};

struct arrow_error_t {
  duckdb_error_data handle;
  /* Release the error returned by an Arrow import. */
  ~arrow_error_t() { duckdb_destroy_error_data(&handle); }
};

struct arrow_batch_t {
  std::shared_ptr<const void> owner;
  std::vector<uint64_t> valid;
  const void *buffers[2]{};
  const void *dict_buffers[2]{};
  const void *root_buffers[1]{};
  ArrowArray column{};
  ArrowArray dict{};
  ArrowArray *children[1]{&column};
};

/* Release a schema wrapper with no allocation of its own. */
void schema_release(ArrowSchema *schema) { schema->release = nullptr; }

/* Release a child view whose buffers are kept by the root. */
void array_release(ArrowArray *array) {
  if (array->dictionary)
    array->dictionary->release(array->dictionary);
  array->release = nullptr;
}

/* Drop the ty buffer owner when DuckDB releases its last reference. */
void batch_release(ArrowArray *array) {
  array->children[0]->release(array->children[0]);
  array->release = nullptr;
  delete static_cast<arrow_batch_t *>(array->private_data);
}

struct array_t {
  ArrowArray handle{};
  /* The importer clears release when it takes ownership. */
  ~array_t() {
    if (handle.release)
      handle.release(&handle);
  }
};

/* Raise an import failure after releasing its error object. */
void check_arrow(duckdb_error_data error) {
  arrow_error_t owner{error};
  if (error && duckdb_error_data_has_error(error))
    throw std::runtime_error(duckdb_error_data_message(error));
}

/* Resolve the Arrow schema for flat or dictionary-encoded integers. */
duckdb_arrow_converted_schema schema_of(source_t &input, bool dictionary) {
  auto &schema = input.schemas[dictionary];
  if (!schema) {
    ArrowSchema values{.format = "i", .release = schema_release};
    ArrowSchema column{.format = dictionary ? "S" : "i",
                       .name = "value",
                       .flags = ARROW_FLAG_NULLABLE,
                       .dictionary = dictionary ? &values : nullptr,
                       .release = schema_release};
    ArrowSchema *children[]{&column};
    ArrowSchema root{.format = "+s",
                     .n_children = 1,
                     .children = children,
                     .release = schema_release};
    check_arrow(duckdb_schema_from_arrow(input.conn, &root, &schema));
    root.release(&root);
  }
  return schema;
}

/* Wrap one span of a ty vector and transfer its owner through Arrow. */
void import_slice(source_t &input, uint32_t start, uint32_t n, chunk_t &out) {
  const ty_chunk_vec_t &vec = input.batch.vec;
  const auto *values = static_cast<const int32_t *>(vec.values);
  auto view = std::make_unique<arrow_batch_t>();
  view->owner = input.batch.owner;
  int64_t nulls = 0;
  if (vec.flags) {
    view->valid.assign((n + 63) / 64, UINT64_MAX);
    for (uint32_t i = 0; i < n; ++i) {
      if (vec.flags[start + i] & TY_VEC_NULL) {
        view->valid[i / 64] &= ~(uint64_t{1} << (i % 64));
        ++nulls;
      }
    }
    if (nulls)
      view->buffers[0] = view->valid.data();
  }
  const bool dictionary = vec.codes != nullptr;
  if (dictionary) {
    view->buffers[1] = vec.codes + start;
    view->dict_buffers[1] = values;
    view->dict = {.length = vec.dict_n,
                  .n_buffers = 2,
                  .buffers = view->dict_buffers,
                  .release = array_release};
  } else {
    view->buffers[1] = values + start;
  }
  view->column = {.length = n,
                  .null_count = nulls,
                  .n_buffers = 2,
                  .buffers = view->buffers,
                  .dictionary = dictionary ? &view->dict : nullptr,
                  .release = array_release};
  array_t array;
  array.handle = {.length = n,
                  .n_buffers = 1,
                  .n_children = 1,
                  .buffers = view->root_buffers,
                  .children = view->children,
                  .release = batch_release,
                  .private_data = view.release()};
  check_arrow(duckdb_data_chunk_from_arrow(
      input.conn, &array.handle, schema_of(input, dictionary), &out.handle));
}

/* Emit a chunk of live rows and leave its value buffers in ty's layout. */
void next_chunk(source_t &input, duckdb_data_chunk out) {
  const auto capacity = static_cast<uint32_t>(duckdb_vector_size());
  for (;;) {
    if (input.offset == input.batch.vec.n) {
      if (!input.read(input.arg, capacity, input.batch)) {
        duckdb_data_chunk_set_size(out, 0);
        return;
      }
      input.offset = 0;
    }
    const uint32_t start = input.offset;
    const uint32_t n = std::min(capacity, input.batch.vec.n - start);
    input.offset += n;
    selection_t sel;
    uint32_t live = n;
    if (!input.batch.deleted.empty()) {
      sel.handle = duckdb_create_selection_vector(n);
      sel_t *indices = duckdb_selection_vector_get_data_ptr(sel.handle);
      live = 0;
      for (uint32_t i = 0; i < n; ++i) {
        if (!input.batch.deleted[start + i])
          indices[live++] = i;
      }
      if (0 == live)
        continue;
    }

    chunk_t chunk;
    import_slice(input, start, n, chunk);
    duckdb_vector col = duckdb_data_chunk_get_vector(out, 0);
    duckdb_vector_reference_vector(
        col, duckdb_data_chunk_get_vector(chunk.handle, 0));
    if (live < n)
      duckdb_slice_vector(col, sel.handle, live);
    duckdb_data_chunk_set_size(out, live);
    return;
  }
}

/* Fill one chunk. Return exceptions to dg after DuckDB unwinds. */
void scan(duckdb_function_info info, duckdb_data_chunk out) {
  if (nullptr == source) {
    duckdb_function_set_error(info, "sm source is missing on this thread");
    return;
  }
  try {
    next_chunk(*source, out);
  } catch (...) {
    source->error = std::current_exception();
    duckdb_function_set_error(info, "sm source failed");
  }
}

/* Open the shared instance and register the source once. */
std::unique_ptr<database_t> open_database() {
  config_t config;
  if (DuckDBError == duckdb_create_config(&config.handle) ||
      DuckDBError == duckdb_set_config(config.handle, "threads", "1") ||
      DuckDBError == duckdb_set_config(config.handle, "async_threads", "0"))
    throw std::runtime_error("could not configure DuckDB");

  // Open a private catalog for execution and keep files out of this probe.
  if (DuckDBError == duckdb_set_config(config.handle, "temp_directory", "") ||
      DuckDBError ==
          duckdb_set_config(config.handle, "enable_external_access", "false"))
    throw std::runtime_error("could not configure DuckDB file access");
  auto db = std::make_unique<database_t>();
  char *message = nullptr;
  if (DuckDBError ==
      duckdb_open_ext(nullptr, &db->handle, config.handle, &message)) {
    std::unique_ptr<char, decltype(&duckdb_free)> error(message, duckdb_free);
    throw std::runtime_error(error ? error.get() : "could not open DuckDB");
  }
  connection_t conn;
  if (DuckDBError == duckdb_connect(db->handle, &conn.handle))
    throw std::runtime_error("could not connect to DuckDB");
  table_function_t table;
  duckdb_table_function_set_name(table.handle, "fx_sm_int4");
  duckdb_table_function_set_bind(table.handle, bind);
  duckdb_table_function_set_init(table.handle, init);
  duckdb_table_function_set_function(table.handle, scan);
  if (DuckDBError == duckdb_register_table_function(conn.handle, table.handle))
    throw std::runtime_error("could not register the sm source in DuckDB");
  return db;
}

/* Open a connection in the shared private instance. */
duckdb_connection connect() {
  static const auto db = open_database();
  duckdb_connection conn = nullptr;
  if (DuckDBError == duckdb_connect(db->handle, &conn))
    throw std::runtime_error("could not connect to DuckDB");
  return conn;
}

struct session_t {
  connection_t conn{connect()};
  statement_t stmt;

  /* Prepare the fixed count once for this digres session. */
  session_t() {
    if (DuckDBError == duckdb_prepare(conn.handle,
                                      "SELECT count(*) FROM fx_sm_int4()"
                                      " WHERE value < CAST(? AS INTEGER)",
                                      &stmt.handle))
      throw std::runtime_error(duckdb_prepare_error(stmt.handle));
  }
};

} // namespace

/* Execute the fixed typed count with the source from the digres session. */
int64_t fx_duckdb_count_lt(fx_read_int4_fn read, void *arg, int32_t bound) {
  thread_local session_t session;
  source_t input{read, arg, session.conn.handle};
  source_scope_t binding(input);
  result_t result;
  if (DuckDBError == duckdb_bind_int32(session.stmt.handle, 1, bound))
    throw std::runtime_error("could not bind DuckDB count bound");
  duckdb_state rc =
      duckdb_execute_prepared(session.stmt.handle, &result.handle);
  if (input.error)
    std::rethrow_exception(input.error);
  if (DuckDBError == rc)
    throw std::runtime_error(duckdb_result_error(&result.handle));
  return duckdb_value_int64(&result.handle, 0, 0);
}
