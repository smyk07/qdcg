#include "core/merkle.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <map>
#include <string_view>

using namespace qdcg::core;

namespace {

FileRecord make_file(const std::string path, const std::string sha256) {
  return FileRecord{
      .path = std::move(path),
      .sha256 = std::move(sha256),
      .language = Lang::Python,
  };
}

std::string fake_hash(const std::string_view seed) {
  std::string h;
  h.reserve(64);

  for (int i = 0; i < 64; ++i) {
    h.push_back("0123456789abcdef"[(seed[i % seed.size()] + i) % 16]);
  }

  return h;
}

} // namespace

TEST_CASE("merkle_root: deterministic for identical input") {
  std::vector<FileRecord> files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
      make_file("c.py", fake_hash("c")),
  };

  auto r1 = merkle_root(files);
  auto r2 = merkle_root(files);

  CHECK(r1 == r2);
}

TEST_CASE("merkle_root: order-independent") {
  std::vector<FileRecord> files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
      make_file("c.py", fake_hash("c")),
  };

  auto r1 = merkle_root(files);

  std::reverse(files.begin(), files.end());
  auto r2 = merkle_root(files);

  std::swap(files[0], files[2]);
  auto r3 = merkle_root(files);

  CHECK(r1 == r2);
  CHECK(r1 == r3);
}

TEST_CASE("merkle_root: returns 64 hex chars") {
  std::vector<FileRecord> files = {
      make_file("a.py", fake_hash("a")),
  };

  auto root = merkle_root(files);

  CHECK(root.size() == 64);
  for (char c : root) {
    auto l = (c >= '0' && c <= '9');
    auto r = (c >= 'a' && c <= 'f');
    CHECK((l || r));
  }
}

TEST_CASE("merkle_root: adding a file changes the root") {
  std::vector<FileRecord> base = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };

  std::vector<FileRecord> with_c = base;
  with_c.push_back(make_file("c.py", fake_hash("c")));

  CHECK(merkle_root(base) != merkle_root(with_c));
}

TEST_CASE("merkle_root: removing a file changes the root") {
  std::vector<FileRecord> base = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
      make_file("c.py", fake_hash("c")),
  };
  std::vector<FileRecord> without_b = {
      make_file("a.py", fake_hash("a")),
      make_file("c.py", fake_hash("c")),
  };

  CHECK(merkle_root(base) != merkle_root(without_b));
}

TEST_CASE("merkle_root: modifying a file's content hash changes the root") {
  std::vector<FileRecord> before = {
      make_file("a.py", fake_hash("original")),
      make_file("b.py", fake_hash("b")),
  };
  std::vector<FileRecord> after = {
      make_file("a.py", fake_hash("modified")),
      make_file("b.py", fake_hash("b")),
  };

  CHECK(merkle_root(before) != merkle_root(after));
}

TEST_CASE("merkle_root: renaming a file changes the root") {
  std::vector<FileRecord> before = {
      make_file("old_name.py", fake_hash("same")),
  };
  std::vector<FileRecord> after = {
      make_file("new_name.py", fake_hash("same")),
  };

  CHECK(merkle_root(before) != merkle_root(after));
}

TEST_CASE("merkle_root: empty set returns a well-defined root") {
  std::vector<FileRecord> empty;
  auto root = merkle_root(empty);

  CHECK(root.size() == 64);
  for (char c : root) {
    auto l = (c >= '0' && c <= '9');
    auto r = (c >= 'a' && c <= 'f');
    CHECK((l || r));
  }
  CHECK(merkle_root(empty) == root);
}

TEST_CASE("merkle_root: single file") {
  std::vector<FileRecord> one = {make_file("only.py", fake_hash("x"))};
  auto root = merkle_root(one);
  CHECK(root.size() == 64);

  std::vector<FileRecord> empty;
  CHECK(root != merkle_root(empty));
}

TEST_CASE("diff_files: identical sets produce no changes") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };
  std::vector<FileRecord> new_files = old_files;

  auto diff = diff_files(old_files, new_files);

  CHECK(diff.empty());
}

TEST_CASE("diff_files: added file") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("a")),
  };
  std::vector<FileRecord> new_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };

  auto diff = diff_files(old_files, new_files);

  REQUIRE(diff.size() == 1);
  CHECK(diff[0].kind == FileChange::Kind::Added);
  CHECK(diff[0].path == "b.py");
}

TEST_CASE("diff_files: removed file") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };
  std::vector<FileRecord> new_files = {
      make_file("a.py", fake_hash("a")),
  };

  auto diff = diff_files(old_files, new_files);

  REQUIRE(diff.size() == 1);
  CHECK(diff[0].kind == FileChange::Kind::Removed);
  CHECK(diff[0].path == "b.py");
}

TEST_CASE("diff_files: modified file") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("old")),
  };
  std::vector<FileRecord> new_files = {
      make_file("a.py", fake_hash("new")),
  };

  auto diff = diff_files(old_files, new_files);

  REQUIRE(diff.size() == 1);
  CHECK(diff[0].kind == FileChange::Kind::Modified);
  CHECK(diff[0].path == "a.py");
}

TEST_CASE("diff_files: add + remove + modify in one diff") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
      make_file("c.py", fake_hash("old_c")),
  };
  std::vector<FileRecord> new_files = {
      make_file("a.py", fake_hash("a")),     // unchanged
      make_file("c.py", fake_hash("new_c")), // modified
      make_file("d.py", fake_hash("d")),     // added
  };

  auto diff = diff_files(old_files, new_files);

  REQUIRE(diff.size() == 3);

  std::map<std::string, FileChange::Kind> by_path;
  for (const auto &c : diff)
    by_path[c.path.string()] = c.kind;

  CHECK(by_path.at("b.py") == FileChange::Kind::Removed);
  CHECK(by_path.at("c.py") == FileChange::Kind::Modified);
  CHECK(by_path.at("d.py") == FileChange::Kind::Added);
  CHECK(!by_path.contains("a.py")); // unchanged, not in diff
}

TEST_CASE("diff_files: empty to non-empty (all added)") {
  std::vector<FileRecord> empty;
  std::vector<FileRecord> new_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };

  auto diff = diff_files(empty, new_files);
  REQUIRE(diff.size() == 2);
  for (const auto &c : diff) {
    CHECK(c.kind == FileChange::Kind::Added);
  }
}

TEST_CASE("diff_files: non-empty to empty (all removed)") {
  std::vector<FileRecord> old_files = {
      make_file("a.py", fake_hash("a")),
      make_file("b.py", fake_hash("b")),
  };
  std::vector<FileRecord> empty;

  auto diff = diff_files(old_files, empty);
  REQUIRE(diff.size() == 2);
  for (const auto &c : diff) {
    CHECK(c.kind == FileChange::Kind::Removed);
  }
}
