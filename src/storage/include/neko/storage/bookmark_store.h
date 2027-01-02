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

// One bookmark entry.
struct Bookmark
{
  std::string id; // stable unique id (hex string)
  std::string url;
  std::string title;
  std::string folder;  // "" = top level
  int64_t created = 0; // unix seconds
};

// A persistent bookmark store backed by the profile's SQLite database.
//
// Threading: internally synchronized — every public method guards its
// mutation/read with |mutex_|; the GUI thread reads copies through All().
class BookmarkStore
{
public:
  explicit BookmarkStore(std::string profile_dir);
  ~BookmarkStore();

  BookmarkStore(const BookmarkStore&) = delete;
  BookmarkStore& operator=(const BookmarkStore&) = delete;

  base::Result<void> Load();
  base::Result<void> Save() const;

  // Adds a bookmark.  Returns the assigned id (empty on failure).
  base::Result<std::string>
  Add(std::string_view url, std::string_view title, std::string_view folder, int64_t now);

  // Removes a bookmark by id.  Returns true if one was removed.
  bool Remove(std::string_view id);

  // Updates the title of a bookmark by id.  Returns true on success.
  bool UpdateTitle(std::string_view id, std::string_view title);

  // All bookmarks (stable order: insertion order).  Copy under lock.
  std::vector<Bookmark> All() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return bookmarks_;
  }

  // Bookmarks in a folder.
  std::vector<const Bookmark*> InFolder(std::string_view folder) const;

  void Clear();
  size_t size() const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return bookmarks_.size();
  }

  const std::string& profile_dir() const
  {
    return profile_dir_;
  }

private:
  mutable std::mutex mutex_;
  std::string profile_dir_;
  mutable std::unique_ptr<detail::SqliteConnection> db_;
  std::vector<Bookmark> bookmarks_;
};

} // namespace neko::storage
