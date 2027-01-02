#pragma once

#include "neko/base/status.h"

#include <cstdint>
#include <memory>
#include <sqlite3.h>
#include <string>
#include <string_view>

namespace neko::storage::detail {

// Thin RAII wrapper around a SQLite connection.  SQLite is an implementation
// detail of neko::storage: the public headers never include <sqlite3.h>.
class SqliteConnection
{
public:
  SqliteConnection() = default;
  ~SqliteConnection();

  SqliteConnection(const SqliteConnection&) = delete;
  SqliteConnection& operator=(const SqliteConnection&) = delete;

  base::Result<void> Open(const std::string& path);
  void Close();

  sqlite3* handle() const
  {
    return db_;
  }

  base::Result<void> Exec(std::string_view sql) const;
  base::Error Error(std::string_view context) const;

private:
  sqlite3* db_ = nullptr;
  std::string path_;
};

// A prepared statement with bound parameters and typed column access.  All
// failures are recorded and surface from Step() (or the first read), so call
// sites can bind linearly and check one Result.
class SqliteStatement
{
public:
  SqliteStatement(sqlite3* db, std::string_view sql);
  ~SqliteStatement();

  SqliteStatement(const SqliteStatement&) = delete;
  SqliteStatement& operator=(const SqliteStatement&) = delete;

  bool valid() const
  {
    return stmt_ != nullptr && error_.ok();
  }

  SqliteStatement& BindText(int index, std::string_view value);
  SqliteStatement& BindInt64(int index, int64_t value);
  SqliteStatement& BindInt(int index, int value);
  SqliteStatement& BindDouble(int index, double value);
  SqliteStatement& BindBlob(int index, std::string_view value);
  SqliteStatement& BindNull(int index);

  void Reset();

  // Returns true when a row is available, false when the statement finished,
  // and an error when preparation, binding or stepping failed.
  base::Result<bool> Step();

  bool ColumnIsNull(int column) const;
  std::string ColumnText(int column) const;
  int64_t ColumnInt64(int column) const;
  double ColumnDouble(int column) const;
  std::string ColumnBlob(int column) const;

private:
  void Fail(std::string_view context, int code);

  sqlite3* db_ = nullptr;
  sqlite3_stmt* stmt_ = nullptr;
  base::Error error_;
};

// Transaction guard: rolls back unless Commit() succeeded.
class SqliteTransaction
{
public:
  explicit SqliteTransaction(SqliteConnection& connection) : connection_(connection) {}

  SqliteTransaction(const SqliteTransaction&) = delete;
  SqliteTransaction& operator=(const SqliteTransaction&) = delete;

  base::Result<void> Begin();
  base::Result<void> Commit();
  ~SqliteTransaction();

private:
  SqliteConnection& connection_;
  bool active_ = false;
};

// Opens <profile_dir>/profile.db (creating the directory/file as needed) and
// applies |schema| idempotently.  Reuses |connection| once opened.
base::Result<void> EnsureProfileDatabase(const std::string& profile_dir,
                                         std::unique_ptr<SqliteConnection>& connection,
                                         std::string_view schema);

} // namespace neko::storage::detail
