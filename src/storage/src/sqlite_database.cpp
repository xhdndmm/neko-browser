#include "sqlite_database.h"

#include "neko/storage/file_util.h"

#include <climits>
#include <limits>
#include <string>
#include <utility>

namespace neko::storage::detail {
namespace {

std::string SqliteMessage(sqlite3* db, std::string_view context)
{
  std::string message(context);
  message += ": ";
  if (db != nullptr) {
    message += sqlite3_errmsg(db);
  } else {
    message += "database is not open";
  }
  return message;
}

bool FitsInt(std::size_t size)
{
  return size <= static_cast<std::size_t>(std::numeric_limits<int>::max());
}

} // namespace

SqliteConnection::~SqliteConnection()
{
  Close();
}

base::Result<void> SqliteConnection::Open(const std::string& path)
{
  Close();
  path_ = path;
  const int rc = sqlite3_open_v2(path.c_str(),
                                 &db_,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                                 nullptr);
  if (rc != SQLITE_OK) {
    base::Error error =
        base::Error::Io(SqliteMessage(db_, "cannot open SQLite database '" + path + "'"));
    if (db_ != nullptr) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    return error;
  }
  sqlite3_busy_timeout(db_, 5000);
  return base::Ok();
}

void SqliteConnection::Close()
{
  if (db_ != nullptr) {
    sqlite3_close(db_);
    db_ = nullptr;
  }
  path_.clear();
}

base::Result<void> SqliteConnection::Exec(std::string_view sql) const
{
  if (db_ == nullptr) {
    return base::Error::Io("SQLite database is not open");
  }
  std::string owned(sql);
  char* error = nullptr;
  const int rc = sqlite3_exec(db_, owned.c_str(), nullptr, nullptr, &error);
  if (rc != SQLITE_OK) {
    std::string message(error != nullptr ? error : sqlite3_errmsg(db_));
    if (error != nullptr) {
      sqlite3_free(error);
    }
    return base::Error::Io("SQLite error: " + message);
  }
  return base::Ok();
}

base::Error SqliteConnection::Error(std::string_view context) const
{
  return base::Error::Io(SqliteMessage(db_, context));
}

SqliteStatement::SqliteStatement(sqlite3* db, std::string_view sql) : db_(db)
{
  if (db_ == nullptr) {
    error_ = base::Error::Io("SQLite database is not open");
    return;
  }
  const int rc = sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &stmt_, nullptr);
  if (rc != SQLITE_OK) {
    Fail("cannot prepare SQLite statement", rc);
  }
}

SqliteStatement::~SqliteStatement()
{
  if (stmt_ != nullptr) {
    sqlite3_finalize(stmt_);
  }
}

void SqliteStatement::Fail(std::string_view context, int code)
{
  if (!error_.ok()) {
    return;
  }
  if (db_ != nullptr) {
    error_ = base::Error::Io(SqliteMessage(db_, context));
  } else {
    error_ = base::Error::Io(std::string(context) + " (SQLite error " + std::to_string(code) + ")");
  }
}

SqliteStatement& SqliteStatement::BindText(int index, std::string_view value)
{
  if (!valid()) {
    return *this;
  }
  if (!FitsInt(value.size())) {
    error_ = base::Error::Io("SQLite text value is too large");
    return *this;
  }
  const int rc = sqlite3_bind_text(
      stmt_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite text parameter", rc);
  }
  return *this;
}

SqliteStatement& SqliteStatement::BindInt64(int index, int64_t value)
{
  if (!valid()) {
    return *this;
  }
  const int rc = sqlite3_bind_int64(stmt_, index, static_cast<sqlite3_int64>(value));
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite integer parameter", rc);
  }
  return *this;
}

SqliteStatement& SqliteStatement::BindInt(int index, int value)
{
  if (!valid()) {
    return *this;
  }
  const int rc = sqlite3_bind_int(stmt_, index, value);
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite integer parameter", rc);
  }
  return *this;
}

SqliteStatement& SqliteStatement::BindDouble(int index, double value)
{
  if (!valid()) {
    return *this;
  }
  const int rc = sqlite3_bind_double(stmt_, index, value);
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite real parameter", rc);
  }
  return *this;
}

SqliteStatement& SqliteStatement::BindBlob(int index, std::string_view value)
{
  if (!valid()) {
    return *this;
  }
  if (!FitsInt(value.size())) {
    error_ = base::Error::Io("SQLite blob value is too large");
    return *this;
  }
  const int rc =
      value.empty()
          ? sqlite3_bind_zeroblob(stmt_, index, 0)
          : sqlite3_bind_blob(
                stmt_, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT);
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite blob parameter", rc);
  }
  return *this;
}

SqliteStatement& SqliteStatement::BindNull(int index)
{
  if (!valid()) {
    return *this;
  }
  const int rc = sqlite3_bind_null(stmt_, index);
  if (rc != SQLITE_OK) {
    Fail("cannot bind SQLite NULL parameter", rc);
  }
  return *this;
}

void SqliteStatement::Reset()
{
  if (stmt_ != nullptr) {
    sqlite3_reset(stmt_);
    sqlite3_clear_bindings(stmt_);
  }
}

base::Result<bool> SqliteStatement::Step()
{
  if (!error_.ok()) {
    return error_;
  }
  if (stmt_ == nullptr) {
    return base::Error::Io("SQLite statement is not prepared");
  }
  const int rc = sqlite3_step(stmt_);
  if (rc == SQLITE_ROW) {
    return true;
  }
  if (rc == SQLITE_DONE) {
    return false;
  }
  Fail("SQLite step failed", rc);
  return error_;
}

bool SqliteStatement::ColumnIsNull(int column) const
{
  return stmt_ == nullptr || sqlite3_column_type(stmt_, column) == SQLITE_NULL;
}

std::string SqliteStatement::ColumnText(int column) const
{
  if (stmt_ == nullptr) {
    return {};
  }
  const auto* text = reinterpret_cast<const char*>(sqlite3_column_text(stmt_, column));
  const int bytes = sqlite3_column_bytes(stmt_, column);
  if (text == nullptr || bytes <= 0) {
    return {};
  }
  return std::string(text, static_cast<std::size_t>(bytes));
}

int64_t SqliteStatement::ColumnInt64(int column) const
{
  if (stmt_ == nullptr) {
    return 0;
  }
  return static_cast<int64_t>(sqlite3_column_int64(stmt_, column));
}

double SqliteStatement::ColumnDouble(int column) const
{
  if (stmt_ == nullptr) {
    return 0;
  }
  return sqlite3_column_double(stmt_, column);
}

std::string SqliteStatement::ColumnBlob(int column) const
{
  if (stmt_ == nullptr) {
    return {};
  }
  const void* blob = sqlite3_column_blob(stmt_, column);
  const int bytes = sqlite3_column_bytes(stmt_, column);
  if (blob == nullptr || bytes <= 0) {
    return {};
  }
  return std::string(static_cast<const char*>(blob), static_cast<std::size_t>(bytes));
}

base::Result<void> SqliteTransaction::Begin()
{
  base::Result<void> began = connection_.Exec("BEGIN IMMEDIATE;");
  if (began) {
    active_ = true;
  }
  return began;
}

base::Result<void> SqliteTransaction::Commit()
{
  base::Result<void> committed = connection_.Exec("COMMIT;");
  if (committed) {
    active_ = false;
  }
  return committed;
}

SqliteTransaction::~SqliteTransaction()
{
  if (active_) {
    (void)connection_.Exec("ROLLBACK;");
  }
}

base::Result<void> EnsureProfileDatabase(const std::string& profile_dir,
                                         std::unique_ptr<SqliteConnection>& connection,
                                         std::string_view schema)
{
  if (!connection) {
    auto created = CreateDirectory(profile_dir);
    if (!created) {
      return created;
    }
    auto opened = std::make_unique<SqliteConnection>();
    auto r = opened->Open(profile_dir + "/profile.db");
    if (!r) {
      return r;
    }
    connection = std::move(opened);
  }
  auto pragma = connection->Exec("PRAGMA foreign_keys = ON;");
  if (!pragma) {
    return pragma;
  }
  return connection->Exec(schema);
}

} // namespace neko::storage::detail
