// Unit tests for neko::platform file primitives (fs.h).
//
// ListDirectory is the engine's only directory enumeration primitive (POSIX
// calls live exclusively in the platform layer per AGENTS.md §11), and the
// system-font scan depends on its determinism (sorted entries) and entry
// classification.

#include "neko/platform/fs.h"

#include <cstdio>
#include <cstdlib>
#include <gtest/gtest.h>
#include <string>
#include <vector>

namespace neko::platform {
namespace {

// A unique scratch directory: <temp>/neko_fs_test_<pid>.  Files are plain
// stdio; directories go through the same primitive under test.
class TempDir
{
public:
  TempDir()
  {
    path_ = std::string(std::getenv("TMPDIR") != nullptr ? std::getenv("TMPDIR") : "/tmp") +
            "/neko_fs_test_" + std::to_string(ProcessId());
    std::remove((path_ + "/b.txt").c_str());
    std::remove((path_ + "/a.txt").c_str());
    std::remove((path_ + "/sub/c.txt").c_str());
    std::remove((path_ + "/sub").c_str());
    std::remove(path_.c_str());
    EXPECT_TRUE(MakeOneDirectory(path_).has_value());
  }

  ~TempDir()
  {
    std::remove((path_ + "/b.txt").c_str());
    std::remove((path_ + "/a.txt").c_str());
    std::remove((path_ + "/sub/c.txt").c_str());
    std::remove((path_ + "/sub").c_str());
    std::remove(path_.c_str());
  }

  const std::string& path() const
  {
    return path_;
  }

private:
  std::string path_;
};

TEST(FsTest, ListsSortedEntriesWithKinds)
{
  TempDir dir;
  {
    std::FILE* a = std::fopen((dir.path() + "/a.txt").c_str(), "wb");
    ASSERT_NE(a, nullptr);
    std::fclose(a);
    std::FILE* b = std::fopen((dir.path() + "/b.txt").c_str(), "wb");
    ASSERT_NE(b, nullptr);
    std::fclose(b);
  }
  ASSERT_TRUE(MakeOneDirectory(dir.path() + "/sub").has_value());

  const auto listing = ListDirectory(dir.path());
  ASSERT_TRUE(listing.has_value()) << listing.error().message();
  ASSERT_EQ(listing.value().size(), 3U);
  // Sorted by name; "." and ".." excluded.
  EXPECT_EQ(listing.value()[0].name, "a.txt");
  EXPECT_EQ(listing.value()[0].kind, DirEntry::Kind::kFile);
  EXPECT_EQ(listing.value()[1].name, "b.txt");
  EXPECT_EQ(listing.value()[1].kind, DirEntry::Kind::kFile);
  EXPECT_EQ(listing.value()[2].name, "sub");
  EXPECT_EQ(listing.value()[2].kind, DirEntry::Kind::kDirectory);
}

TEST(FsTest, EmptyDirectoryIsNotAnError)
{
  TempDir dir;
  const auto listing = ListDirectory(dir.path());
  ASSERT_TRUE(listing.has_value());
  EXPECT_TRUE(listing.value().empty());
}

TEST(FsTest, MissingDirectoryIsAnError)
{
  const auto listing = ListDirectory("/nonexistent/neko_fs_test_dir");
  EXPECT_FALSE(listing.has_value());
}

TEST(FsTest, DoesNotListDotEntries)
{
  TempDir dir;
  {
    std::FILE* f = std::fopen((dir.path() + "/only.txt").c_str(), "wb");
    ASSERT_NE(f, nullptr);
    std::fclose(f);
  }
  const auto listing = ListDirectory(dir.path());
  ASSERT_TRUE(listing.has_value());
  for (const DirEntry& entry : listing.value()) {
    EXPECT_NE(entry.name, ".");
    EXPECT_NE(entry.name, "..");
  }
}

} // namespace
} // namespace neko::platform
