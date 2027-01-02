#pragma once

#include "neko/base/status.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace neko::storage {

namespace detail {
class SqliteConnection;
}

// One entry in the browsing history.
struct HistoryEntry
{
  std::string url;
  std::string title;
  int64_t last_visit = 0; // unix seconds
  int64_t visit_count = 1;
};

// A persistent browsing history stored in the profile's SQLite database.
//
// Entries are keyed by URL: revisiting updates the visit count and timestamp
// instead of inserting a duplicate.
//
// Threading: internally synchronized — every public method guards its
// mutation/read with |mutex_|; the GUI thread reads copies through All().
class HistoryStore
{
public:
  explicit HistoryStore(std::string profile_dir);
  ~HistoryStore();

  HistoryStore(const HistoryStore&) = delete;
  HistoryStore& operator=(const HistoryStore&) = delete;

  base::Result<void> Load();
  base::Result<void> Save() const;

  // Records a visit to |url| at |now|, updating the existing entry if any.
  void RecordVisit(std::string_view url, std::string_view title, int64_t now);

  // All entries sorted by last_visit (most recent first).  Copy under lock.
  std::vector<HistoryEntry> All() const;

  // Entries whose URL or title contains |query| (case-insensitive).
  std::vector<HistoryEntry> Search(std::string_view query) const;

  // Removes one URL.  Returns true if an entry was removed.
  bool Remove(std::string_view url);

  void Clear();
  size_t size() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
  }
  bool empty() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.empty();
  }

  const std::string& profile_dir() const
  {
    return profile_dir_;
  }

private:
  // All entries sorted by last_visit, with |mutex_| already held.
  std::vector<HistoryEntry> AllLocked() const;

  mutable std::mutex mutex_;
  std::string profile_dir_;
  mutable std::unique_ptr<detail::SqliteConnection> db_;
  std::vector<HistoryEntry> entries_;
};

} // namespace neko::storage
