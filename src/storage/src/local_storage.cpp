#include "neko/storage/local_storage.h"

#include "sqlite_database.h"

#include <mutex>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace neko::storage {
namespace {

constexpr std::string_view kLocalStorageSchema = R"sql(
CREATE TABLE IF NOT EXISTS local_storage (
  origin TEXT NOT NULL,
  key TEXT NOT NULL,
  value TEXT NOT NULL
);
)sql";

} // namespace

LocalStorage::LocalStorage(std::string profile_dir) : profile_dir_(std::move(profile_dir)) {}

LocalStorage::~LocalStorage() = default;

base::Result<void> LocalStorage::Load()
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kLocalStorageSchema);
  if (!opened) {
    return opened;
  }
  entries_.clear();
  detail::SqliteStatement query(db_->handle(),
                                "SELECT origin, key, value FROM local_storage ORDER BY rowid");
  while (true) {
    auto row = query.Step();
    if (!row) {
      return row.error();
    }
    if (!row.value()) {
      break;
    }
    entries_.emplace_back(query.ColumnText(0), query.ColumnText(1), query.ColumnText(2));
  }
  return base::Ok();
}

base::Result<void> LocalStorage::Save() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kLocalStorageSchema);
  if (!opened) {
    return opened;
  }
  detail::SqliteTransaction transaction(*db_);
  auto began = transaction.Begin();
  if (!began) {
    return began;
  }
  auto cleared = db_->Exec("DELETE FROM local_storage;");
  if (!cleared) {
    return cleared;
  }
  detail::SqliteStatement insert(db_->handle(),
                                 "INSERT INTO local_storage(origin, key, value) VALUES (?, ?, ?)");
  for (const auto& [origin, key, value] : entries_) {
    insert.Reset();
    insert.BindText(1, origin).BindText(2, key).BindText(3, value);
    auto step = insert.Step();
    if (!step) {
      return step.error();
    }
    if (step.value()) {
      return base::Error::Io("unexpected row while inserting local storage entry");
    }
  }
  return transaction.Commit();
}

void LocalStorage::SetItem(std::string_view origin, std::string_view key, std::string_view value)
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& [o, k, v] : entries_) {
    if (o == origin && k == key) {
      v = std::string(value);
      return;
    }
  }
  entries_.emplace_back(std::string(origin), std::string(key), std::string(value));
}

std::optional<std::string> LocalStorage::GetItem(std::string_view origin,
                                                 std::string_view key) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& [o, k, v] : entries_) {
    if (o == origin && k == key) {
      return v;
    }
  }
  return std::nullopt;
}

bool LocalStorage::RemoveItem(std::string_view origin, std::string_view key)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const std::size_t before = entries_.size();
  std::erase_if(entries_,
                [&](const auto& e) { return std::get<0>(e) == origin && std::get<1>(e) == key; });
  return entries_.size() != before;
}

void LocalStorage::Clear(std::string_view origin)
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::erase_if(entries_, [&](const auto& e) { return std::get<0>(e) == origin; });
}

void LocalStorage::ClearAll()
{
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
}

std::vector<std::pair<std::string, std::string>> LocalStorage::All(std::string_view origin) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<std::pair<std::string, std::string>> out;
  for (const auto& [o, k, v] : entries_) {
    if (o == origin) {
      out.emplace_back(k, v);
    }
  }
  return out;
}

} // namespace neko::storage
