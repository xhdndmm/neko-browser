#include "neko/storage/preferences.h"

#include "sqlite_database.h"

#include <algorithm>

namespace neko::storage {
namespace {

constexpr std::string_view kPreferencesSchema = R"sql(
CREATE TABLE IF NOT EXISTS preferences (
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL
);
)sql";

} // namespace

PreferencesStore::PreferencesStore(std::string profile_dir) : profile_dir_(std::move(profile_dir))
{}

PreferencesStore::~PreferencesStore() = default;

base::Result<void> PreferencesStore::Load()
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kPreferencesSchema);
  if (!opened) {
    return opened;
  }
  entries_.clear();
  detail::SqliteStatement query(db_->handle(), "SELECT key, value FROM preferences ORDER BY rowid");
  while (true) {
    auto row = query.Step();
    if (!row) {
      return row.error();
    }
    if (!row.value()) {
      break;
    }
    entries_.emplace_back(query.ColumnText(0), query.ColumnText(1));
  }
  return base::Ok();
}

base::Result<void> PreferencesStore::Save() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kPreferencesSchema);
  if (!opened) {
    return opened;
  }
  detail::SqliteTransaction transaction(*db_);
  auto began = transaction.Begin();
  if (!began) {
    return began;
  }
  auto cleared = db_->Exec("DELETE FROM preferences;");
  if (!cleared) {
    return cleared;
  }
  detail::SqliteStatement insert(db_->handle(),
                                 "INSERT INTO preferences(key, value) VALUES (?, ?)");
  for (const auto& [key, value] : entries_) {
    insert.Reset();
    insert.BindText(1, key).BindText(2, value);
    auto step = insert.Step();
    if (!step) {
      return step.error();
    }
    if (step.value()) {
      return base::Error::Io("unexpected row while inserting preference");
    }
  }
  return transaction.Commit();
}

std::string PreferencesStore::Get(std::string_view key, std::string_view fallback) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& [entry_key, entry_value] : entries_) {
    if (entry_key == key) {
      return entry_value;
    }
  }
  return std::string(fallback);
}

void PreferencesStore::Set(std::string_view key, std::string_view value)
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& [entry_key, entry_value] : entries_) {
    if (entry_key == key) {
      entry_value = std::string(value);
      return;
    }
  }
  entries_.emplace_back(std::string(key), std::string(value));
}

bool PreferencesStore::Unset(std::string_view key)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = std::find_if(
      entries_.begin(), entries_.end(), [&](const auto& entry) { return entry.first == key; });
  if (it == entries_.end()) {
    return false;
  }
  entries_.erase(it);
  return true;
}

bool PreferencesStore::Has(std::string_view key) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return std::any_of(
      entries_.begin(), entries_.end(), [&](const auto& entry) { return entry.first == key; });
}

std::vector<std::pair<std::string, std::string>> PreferencesStore::All() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return entries_;
}

} // namespace neko::storage
