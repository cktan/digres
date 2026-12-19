/* Copyright (c) 2026 CK Tan
 * SPDX-License-Identifier: MIT
 */
#include "duckdb_count.h"

#include <algorithm>
#include <exception>
#include <memory>
#include <stdexcept>
#include <string>

#include "duckdb.h"

namespace {

struct source_t {
  fx_read_int4_fn read;
  void *arg;
  std::exception_ptr error;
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

/* Fill one chunk. Return exceptions to dg after DuckDB unwinds. */
void scan(duckdb_function_info info, duckdb_data_chunk out) {
  if (nullptr == source) {
    duckdb_function_set_error(info, "sm source is missing on this thread");
    return;
  }
  try {
    duckdb_vector col = duckdb_data_chunk_get_vector(out, 0);
    duckdb_vector_ensure_validity_writable(col);
    auto *values = static_cast<int32_t *>(duckdb_vector_get_data(col));
    uint64_t *valid = duckdb_vector_get_validity(col);
    size_t capacity = duckdb_vector_size();
    std::fill_n(valid, (capacity + 63) / 64, UINT64_MAX);
    duckdb_data_chunk_set_size(
        out, source->read(source->arg, values, valid, capacity));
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
  source_t input{read, arg, {}};
  source_scope_t binding(input);
  thread_local session_t session;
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
