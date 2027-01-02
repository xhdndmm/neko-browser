#include "neko/storage/history_store.h"

#include "neko/base/string_util.h"

#include "sqlite_database.h"

#include <algorithm>

namespace neko::storage {
namespace {

constexpr std::string_view kHistorySchema = R"sql(
CREATE TABLE IF NOT EXISTS history (
  url TEXT NOT NULL UNIQUE,
  title TEXT NOT NULL,
  last_visit INTEGER NOT NULL,
  visit_count INTEGER NOT NULL
);
)sql";

} // namespace

HistoryStore::HistoryStore(std::string profile_dir) : profile_dir_(std::move(profile_dir)) {}

HistoryStore::~HistoryStore() = default;

base::Result<void> HistoryStore::Load()
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kHistorySchema);
  if (!opened) {
    return opened;
  }
  entries_.clear();
  detail::SqliteStatement query(
      db_->handle(), "SELECT url, title, last_visit, visit_count FROM history ORDER BY rowid");
  while (true) {
    auto row = query.Step();
    if (!row) {
      return row.error();
    }
    if (!row.value()) {
      break;
    }
    HistoryEntry entry;
    entry.url = query.ColumnText(0);
    entry.title = query.ColumnText(1);
    entry.last_visit = query.ColumnInt64(2);
    entry.visit_count = query.ColumnInt64(3);
    entries_.push_back(std::move(entry));
  }
  return base::Ok();
}

base::Result<void> HistoryStore::Save() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kHistorySchema);
  if (!opened) {
    return opened;
  }
  detail::SqliteTransaction transaction(*db_);
  auto began = transaction.Begin();
  if (!began) {
    return began;
  }
  auto cleared = db_->Exec("DELETE FROM history;");
  if (!cleared) {
    return cleared;
  }
  detail::SqliteStatement insert(
      db_->handle(),
      "INSERT INTO history(url, title, last_visit, visit_count) VALUES (?, ?, ?, ?)");
  for (const auto& entry : entries_) {
    insert.Reset();
    insert.BindText(1, entry.url)
        .BindText(2, entry.title)
        .BindInt64(3, entry.last_visit)
        .BindInt64(4, entry.visit_count);
    auto step = insert.Step();
    if (!step) {
      return step.error();
    }
    if (step.value()) {
      return base::Error::Io("unexpected row while inserting history entry");
    }
  }
  return transaction.Commit();
}

void HistoryStore::RecordVisit(std::string_view url, std::string_view title, int64_t now)
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& e : entries_) {
    if (e.url == url) {
      e.title = std::string(title);
      e.last_visit = now;
      ++e.visit_count;
      return;
    }
  }
  entries_.push_back(HistoryEntry{std::string(url), std::string(title), now, 1});
}

std::vector<HistoryEntry> HistoryStore::All() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  return AllLocked();
}

std::vector<HistoryEntry> HistoryStore::AllLocked() const
{
  std::vector<HistoryEntry> out = entries_;
  std::stable_sort(out.begin(), out.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
    return a.last_visit > b.last_visit;
  });
  return out;
}

std::vector<HistoryEntry> HistoryStore::Search(std::string_view query) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (query.empty())
    return AllLocked();
  const std::string needle = base::ToLower(query);
  std::vector<HistoryEntry> out;
  for (const auto& e : entries_) {
    if (base::ToLower(e.url).find(needle) != std::string::npos ||
        base::ToLower(e.title).find(needle) != std::string::npos) {
      out.push_back(e);
    }
  }
  std::stable_sort(out.begin(), out.end(), [](const HistoryEntry& a, const HistoryEntry& b) {
    return a.last_visit > b.last_visit;
  });
  return out;
}

bool HistoryStore::Remove(std::string_view url)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const size_t before = entries_.size();
  std::erase_if(entries_, [&](const HistoryEntry& e) { return e.url == url; });
  return entries_.size() != before;
}

void HistoryStore::Clear()
{
  std::lock_guard<std::mutex> lock(mutex_);
  entries_.clear();
}

} // namespace neko::storage
