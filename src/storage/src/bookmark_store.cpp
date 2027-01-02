#include "neko/storage/bookmark_store.h"

#include "sqlite_database.h"

#include <random>

namespace neko::storage {
namespace {

constexpr char kHex[] = "0123456789abcdef";

std::string NewId()
{
  std::random_device rd;
  std::uniform_int_distribution<int> dist(0, 15);
  std::string id(16, '0');
  for (char& c : id)
    c = kHex[dist(rd)];
  return id;
}

} // namespace

namespace {

constexpr std::string_view kBookmarkSchema = R"sql(
CREATE TABLE IF NOT EXISTS bookmarks (
  id TEXT NOT NULL UNIQUE,
  url TEXT NOT NULL,
  title TEXT NOT NULL,
  folder TEXT NOT NULL,
  created INTEGER NOT NULL
);
)sql";

} // namespace

BookmarkStore::BookmarkStore(std::string profile_dir) : profile_dir_(std::move(profile_dir)) {}

BookmarkStore::~BookmarkStore() = default;

base::Result<void> BookmarkStore::Load()
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kBookmarkSchema);
  if (!opened) {
    return opened;
  }
  bookmarks_.clear();
  detail::SqliteStatement query(
      db_->handle(), "SELECT id, url, title, folder, created FROM bookmarks ORDER BY rowid");
  while (true) {
    auto row = query.Step();
    if (!row) {
      return row.error();
    }
    if (!row.value()) {
      break;
    }
    Bookmark bookmark;
    bookmark.id = query.ColumnText(0);
    bookmark.url = query.ColumnText(1);
    bookmark.title = query.ColumnText(2);
    bookmark.folder = query.ColumnText(3);
    bookmark.created = query.ColumnInt64(4);
    bookmarks_.push_back(std::move(bookmark));
  }
  return base::Ok();
}

base::Result<void> BookmarkStore::Save() const
{
  std::lock_guard<std::mutex> lock(mutex_);
  auto opened = detail::EnsureProfileDatabase(profile_dir_, db_, kBookmarkSchema);
  if (!opened) {
    return opened;
  }
  detail::SqliteTransaction transaction(*db_);
  auto began = transaction.Begin();
  if (!began) {
    return began;
  }
  auto cleared = db_->Exec("DELETE FROM bookmarks;");
  if (!cleared) {
    return cleared;
  }
  detail::SqliteStatement insert(
      db_->handle(),
      "INSERT INTO bookmarks(id, url, title, folder, created) VALUES (?, ?, ?, ?, ?)");
  for (const auto& bookmark : bookmarks_) {
    insert.Reset();
    insert.BindText(1, bookmark.id)
        .BindText(2, bookmark.url)
        .BindText(3, bookmark.title)
        .BindText(4, bookmark.folder)
        .BindInt64(5, bookmark.created);
    auto step = insert.Step();
    if (!step) {
      return step.error();
    }
    if (step.value()) {
      return base::Error::Io("unexpected row while inserting bookmark");
    }
  }
  return transaction.Commit();
}

base::Result<std::string> BookmarkStore::Add(std::string_view url,
                                             std::string_view title,
                                             std::string_view folder,
                                             int64_t now)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (url.empty()) {
    return base::Error::InvalidArgument("bookmark url must not be empty");
  }
  const std::string id = NewId();
  bookmarks_.push_back(
      Bookmark{id, std::string(url), std::string(title), std::string(folder), now});
  return id;
}

bool BookmarkStore::Remove(std::string_view id)
{
  std::lock_guard<std::mutex> lock(mutex_);
  const size_t before = bookmarks_.size();
  std::erase_if(bookmarks_, [&](const Bookmark& b) { return b.id == id; });
  return bookmarks_.size() != before;
}

bool BookmarkStore::UpdateTitle(std::string_view id, std::string_view title)
{
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& b : bookmarks_) {
    if (b.id == id) {
      b.title = std::string(title);
      return true;
    }
  }
  return false;
}

std::vector<const Bookmark*> BookmarkStore::InFolder(std::string_view folder) const
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::vector<const Bookmark*> out;
  for (const auto& b : bookmarks_) {
    if (b.folder == folder)
      out.push_back(&b);
  }
  return out;
}

void BookmarkStore::Clear()
{
  std::lock_guard<std::mutex> lock(mutex_);
  bookmarks_.clear();
}

} // namespace neko::storage
