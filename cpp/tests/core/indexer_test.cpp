#include "core/indexer.hpp"
#include "core/manifest.hpp"
#include "core/snapshot.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string_view>

using namespace qdcg::core;

namespace {

namespace fs = std::filesystem;

fs::path make_repo(std::string_view content) {
  auto repo = fs::temp_directory_path() / "qdcg-prune-test";
  fs::remove_all(repo);
  fs::create_directories(repo);
  std::ofstream(repo / "demo.py") << content;
  return repo;
}

std::vector<fs::path> snapshot_files(const fs::path &qdcg_dir) {
  std::vector<fs::path> out;
  for (const auto &e : fs::directory_iterator(qdcg_dir)) {
    if (e.path().extension() == ".qdcg")
      out.push_back(e.path());
  }
  return out;
}

const Node *find_node(const Graph &g, std::string_view qualified_name) {
  for (const Node &n : g.nodes) {
    if (n.qualified_name == qualified_name)
      return &n;
  }

  return nullptr;
}

bool has_edge(const Graph &g, std::string_view src_qname,
              std::string_view dst_qname, EdgeKind kind) {
  const Node *src = find_node(g, src_qname);
  const Node *dst = find_node(g, dst_qname);

  if (!src || !dst)
    return false;

  return std::ranges::any_of(g.edges, [&](const Edge &e) {
    return e.src == src->id && e.dst == dst->id && e.kind == kind;
  });
}

bool has_outgoing_kind(const Graph &g, std::string_view src_qname,
                       EdgeKind kind) {
  const Node *src = find_node(g, src_qname);

  if (!src)
    return false;

  return std::ranges::any_of(g.edges, [&](const Edge &e) {
    return e.src == src->id && e.kind == kind;
  });
}

IndexResult run_full(const IndexOptions &opts) {
  auto update = build_full(opts);
  return commit_snapshot(opts, update.graph, update.result);
}

IndexResult run_incremental(const IndexOptions &opts) {
  auto update = build_incremental(opts);
  return commit_snapshot(opts, update.graph, update.result);
}

} // namespace

TEST_CASE("indexer: build_full does not commit the snapshot") {
  auto repo = make_repo("def foo():\n    pass\n");
  auto qdcg_dir = repo / ".qdcg";

  IndexOptions opts{repo, qdcg_dir, ""};
  auto update = build_full(opts);

  CHECK(update.result.status == BuildStatus::Built);
  CHECK(update.graph.node_count() > 0);
  CHECK_FALSE(fs::exists(qdcg_dir / "manifest.json"));
  CHECK(snapshot_files(qdcg_dir).empty());

  auto r = commit_snapshot(opts, update.graph, update.result);
  CHECK(r.status == BuildStatus::Built);
  CHECK(fs::exists(qdcg_dir / "manifest.json"));
  CHECK(snapshot_files(qdcg_dir).size() == 1);

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full creates one snapshot on fresh repo") {
  auto repo = make_repo("def foo():\n    pass\n");
  auto qdcg_dir = repo / ".qdcg";

  IndexOptions opts{repo, qdcg_dir, ""};
  auto r = run_full(opts);

  CHECK(r.status == BuildStatus::Built);
  CHECK_FALSE(r.snapshot_filename.empty());

  Manifest m(qdcg_dir / "manifest.json");
  CHECK(m.snapshots.size() == 1);
  CHECK(m.snapshots.front() == r.snapshot_filename);
  CHECK(m.git_head == "");
  CHECK(m.built_at.ends_with("Z"));

  CHECK(snapshot_files(qdcg_dir).size() == 1);

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full attaches local Contains edges") {
  auto repo = make_repo("class C:\n"
                        "    def m(self, x):\n"
                        "        pass\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r = run_full(opts);
  REQUIRE(r.status == BuildStatus::Built);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "demo.C", "demo.C.m", EdgeKind::Contains));
  CHECK(has_edge(g, "demo.C.m", "demo.C.m.self", EdgeKind::Contains));
  CHECK(has_edge(g, "demo.C.m", "demo.C.m.x", EdgeKind::Contains));

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full attaches semantic edges") {
  auto repo = make_repo("class Base:\n"
                        "    pass\n"
                        "class C(Base):\n"
                        "    def run(self):\n"
                        "        self.helper()\n"
                        "    def helper(self):\n"
                        "        pass\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r = run_full(opts);
  REQUIRE(r.status == BuildStatus::Built);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "demo.C", "demo.Base", EdgeKind::Inherits));
  CHECK(has_edge(g, "demo.C.run", "demo.C.helper", EdgeKind::Calls));

  const auto inherits = std::ranges::find_if(
      g.edges, [&](const Edge &e) { return e.kind == EdgeKind::Inherits; });
  REQUIRE(inherits != g.edges.end());
  CHECK(inherits->location.line == 3);

  const auto calls = std::ranges::find_if(
      g.edges, [&](const Edge &e) { return e.kind == EdgeKind::Calls; });
  REQUIRE(calls != g.edges.end());
  CHECK(calls->location.line == 5);

#ifdef _WIN32
  CHECK(calls->default_snippet == "        self.helper()\r\n");
#else
  CHECK(calls->default_snippet == "        self.helper()\n");
#endif // _WIN32

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full retains multiple semantic edge locations") {
  auto repo = make_repo("def target():\n"
                        "    pass\n"
                        "def caller():\n"
                        "    target()\n"
                        "    target()\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r = run_full(opts);
  REQUIRE(r.status == BuildStatus::Built);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  const Node *src = find_node(g, "demo.caller");
  const Node *dst = find_node(g, "demo.target");
  REQUIRE(src != nullptr);
  REQUIRE(dst != nullptr);

  std::vector<std::uint64_t> lines;
  for (const Edge &edge : g.edges) {
    if (edge.src == src->id && edge.dst == dst->id &&
        edge.kind == EdgeKind::Calls)
      lines.push_back(edge.location.line);
  }

  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == 4);
  CHECK(lines[1] == 5);

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full is idempotent") {
  auto repo = make_repo("def foo():\n    pass\n");
  auto qdcg_dir = repo / ".qdcg";

  IndexOptions opts{repo, qdcg_dir, ""};
  auto r1 = run_full(opts);
  REQUIRE(r1.status == BuildStatus::Built);

  auto r2 = run_full(opts);
  CHECK(r2.status == BuildStatus::Unchanged);
  CHECK(r2.snapshot_filename == r1.snapshot_filename);

  Manifest m(qdcg_dir / "manifest.json");
  CHECK(m.snapshots.size() == 1);
  CHECK(snapshot_files(qdcg_dir).size() == 1);

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full prunes to 3 snapshots") {
  auto repo = make_repo("v0\n");
  auto qdcg_dir = repo / ".qdcg";

  IndexOptions opts{repo, qdcg_dir, ""};

  std::vector<std::string> filenames;
  for (int i = 0; i < 5; ++i) {
    std::ofstream(repo / "demo.py") << "v" << i << "\n";
    auto r = run_full(opts);
    REQUIRE(r.status == BuildStatus::Built);
    filenames.push_back(r.snapshot_filename);
  }

  std::set<std::string> unique(filenames.begin(), filenames.end());
  CHECK(unique.size() == 5);

  Manifest m(qdcg_dir / "manifest.json");
  REQUIRE(m.snapshots.size() == 3);
  CHECK(m.snapshots[0] == filenames[4]);
  CHECK(m.snapshots[1] == filenames[3]);
  CHECK(m.snapshots[2] == filenames[2]);

  auto files = snapshot_files(qdcg_dir);
  CHECK(files.size() == 3);

  std::set<std::string> on_disk;
  for (const auto &f : files)
    on_disk.insert(f.filename().string());
  CHECK(on_disk.contains(filenames[2]));
  CHECK(on_disk.contains(filenames[3]));
  CHECK(on_disk.contains(filenames[4]));
  CHECK_FALSE(on_disk.contains(filenames[0]));
  CHECK_FALSE(on_disk.contains(filenames[1]));

  fs::remove_all(repo);
}

TEST_CASE("indexer: rebuilding an old snapshot promotes it to current") {
  auto repo = make_repo("v0\n");
  auto qdcg_dir = repo / ".qdcg";

  IndexOptions opts{repo, qdcg_dir, ""};

  std::vector<std::string> filenames;
  for (int i = 0; i < 3; ++i) {
    std::ofstream(repo / "demo.py") << "v" << i << "\n";
    filenames.push_back(run_full(opts).snapshot_filename);
  }

  std::ofstream(repo / "demo.py") << "v0\n";
  auto r = run_full(opts);

  CHECK(r.status == BuildStatus::Built);
  CHECK(r.snapshot_filename == filenames[0]);

  Manifest m(qdcg_dir / "manifest.json");
  CHECK(m.snapshots.size() == 3);
  CHECK(m.snapshots.front() == filenames[0]);

  CHECK(snapshot_files(qdcg_dir).size() == 3);

  fs::remove_all(repo);
}

TEST_CASE("build_incremental: only re-extracts changed files") {
  auto repo = make_repo("def a(): pass\ndef b(): pass\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r1 = run_full(opts);
  REQUIRE(r1.status != BuildStatus::Failed);

  std::ofstream(repo / "demo.py")
      << "def a(): pass\ndef b(): pass\ndef c(): pass\n";

  auto r2 = run_incremental(opts);

  CHECK(r2.status == BuildStatus::Reindexed);
  CHECK(r2.snapshot_filename != r1.snapshot_filename);

  Graph g = snapshot_load(snapshot_path(opts.qdcg_dir, r2.snapshot_filename));

  CHECK(g.find_exact("demo.a").size() == 1);
  CHECK(g.find_exact("demo.c").size() == 1);

  fs::remove_all(repo);
}

TEST_CASE("build_incremental: preserves and adds local edges") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-local-edges";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "class A:\n"
                                  "    def m(self):\n"
                                  "        pass\n";
  std::ofstream(repo / "b.py") << "class B:\n"
                                  "    def n(self):\n"
                                  "        pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  std::ofstream(repo / "b.py") << "class B:\n"
                                  "    def n(self):\n"
                                  "        pass\n"
                                  "    def o(self):\n"
                                  "        pass\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "a.A", "a.A.m", EdgeKind::Contains));
  CHECK(has_edge(g, "b.B", "b.B.o", EdgeKind::Contains));
  CHECK(has_edge(g, "b.B.o", "b.B.o.self", EdgeKind::Contains));

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: unchanged repo is a no-op") {
  auto repo = make_repo("def foo(): pass\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};
  auto r1 = run_full(opts);

  auto r2 = run_incremental(opts);

  CHECK(r2.status == BuildStatus::Unchanged);
  CHECK(r2.snapshot_filename == r1.snapshot_filename);

  fs::remove_all(repo);
}

TEST_CASE("build_incremental: falls back to full on missing manifest") {
  auto repo = make_repo("def foo(): pass\n");
  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r = run_incremental(opts);

  CHECK(r.status == BuildStatus::Built);
  CHECK(fs::exists(repo / ".qdcg" / "manifest.json"));

  fs::remove_all(repo);
}

TEST_CASE("indexer: build_full returns warnings for syntax errors") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-full-syntax";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "good.py") << "def good(): pass\n";
  std::ofstream(repo / "bad.py") << "def broken(:\n    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};

  auto r = run_full(opts);
  REQUIRE(r.status == BuildStatus::BuiltWithWarnings);
  REQUIRE(r.warnings.size() == 1);
  CHECK(r.warnings[0].path == "bad.py");
  CHECK(r.warnings[0].message.find("syntax errors") != std::string::npos);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));
  CHECK(g.find_exact("good.good").size() == 1);
  CHECK(g.find_exact("bad.broken").empty());

  auto r2 = run_full(opts);
  CHECK(r2.status == BuildStatus::UnchangedWithWarnings);
  REQUIRE(r2.warnings.size() == 1);

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: syntax errors skip only the changed file") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-syntax";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "def a(): pass\n";
  std::ofstream(repo / "b.py") << "def b(): pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status != BuildStatus::Failed);

  std::ofstream(repo / "a.py") << "def broken(:\n    pass\n";
  std::ofstream(repo / "b.py") << "def b2(): pass\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::ReindexedWithWarnings);
  REQUIRE(r.warnings.size() == 1);
  CHECK(r.warnings[0].path == "a.py");
  CHECK(r.warnings[0].message.find("syntax errors") != std::string::npos);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));
  CHECK(g.find_exact("a.a").empty());
  CHECK(g.find_exact("b.b2").size() == 1);

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: multiple files don't drift IDs") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-multi";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "def a(): pass\n";
  std::ofstream(repo / "b.py") << "def b(): pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status != BuildStatus::Failed);

  std::ofstream(repo / "a.py") << "def a(): pass\ndef c(): pass\n";

  auto r = run_incremental(opts);
  CHECK(r.status != BuildStatus::Failed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));
  for (std::size_t i = 0; i < g.file_count(); ++i) {
    CHECK(g.files[i].id == i);
    CHECK(g.nodes[i].id == i);
    CHECK(g.nodes[i].kind == NodeKind::File);
  }

  std::filesystem::remove_all(repo);
}

TEST_CASE(
    "build_incremental: re-resolves unchanged caller after target changes") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-sema-affected";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "from b import foo\n"
                                  "def call():\n"
                                  "    foo()\n";
  std::ofstream(repo / "b.py") << "def foo():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  auto first = snapshot_load(snapshot_path(
      opts.qdcg_dir,
      Manifest(opts.qdcg_dir / "manifest.json").snapshots.front()));
  REQUIRE(has_edge(first, "a.call", "b.foo", EdgeKind::Calls));
  CHECK(has_edge(first, "a.py", "b.py", EdgeKind::Imports));

  // Same symbol set in b.py, so this exercises the affected-file path rather
  // than the global fallback.
  std::ofstream(repo / "b.py") << "def foo():\n"
                                  "    return 1\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "a.call", "b.foo", EdgeKind::Calls));
  CHECK(has_edge(g, "a.py", "b.py", EdgeKind::Imports));

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: global fallback removes stale renamed calls") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-sema-rename";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "from b import foo\n"
                                  "def call():\n"
                                  "    foo()\n";
  std::ofstream(repo / "b.py") << "def foo():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  std::ofstream(repo / "b.py") << "def bar():\n"
                                  "    pass\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(g.find_exact("b.foo").empty());
  CHECK(g.find_exact("b.bar").size() == 1);
  CHECK_FALSE(has_outgoing_kind(g, "a.call", EdgeKind::Calls));
  CHECK(has_edge(g, "a.py", "b.py", EdgeKind::Imports));

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: changed file re-resolves its imports") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-sema-alias";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "from b import foo as target\n"
                                  "def call():\n"
                                  "    target()\n";
  std::ofstream(repo / "b.py") << "def foo():\n"
                                  "    pass\n"
                                  "def bar():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  auto first = snapshot_load(snapshot_path(
      opts.qdcg_dir,
      Manifest(opts.qdcg_dir / "manifest.json").snapshots.front()));
  REQUIRE(has_edge(first, "a.call", "b.foo", EdgeKind::Calls));

  std::ofstream(repo / "a.py") << "from b import bar as target\n"
                                  "def call():\n"
                                  "    target()\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "a.call", "b.bar", EdgeKind::Calls));
  CHECK_FALSE(has_edge(g, "a.call", "b.foo", EdgeKind::Calls));

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: preserves unaffected semantic edges") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-sema-copy";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "def target():\n"
                                  "    pass\n";
  std::ofstream(repo / "b.py") << "def unrelated():\n"
                                  "    pass\n";
  std::ofstream(repo / "c.py") << "from a import target\n"
                                  "def call():\n"
                                  "    target()\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  std::ofstream(repo / "b.py") << "def unrelated():\n"
                                  "    return 1\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));

  CHECK(has_edge(g, "c.call", "a.target", EdgeKind::Calls));
  CHECK(has_edge(g, "c.py", "a.py", EdgeKind::Imports));

  std::filesystem::remove_all(repo);
}

TEST_CASE(
    "build_incremental: added and removed files trigger global semantics") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-inc-sema-files";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "def a():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  std::ofstream(repo / "b.py") << "def b():\n"
                                  "    pass\n";
  auto added = run_incremental(opts);
  REQUIRE(added.status == BuildStatus::Reindexed);

  auto with_b =
      snapshot_load(snapshot_path(opts.qdcg_dir, added.snapshot_filename));
  CHECK(with_b.find_exact("b.b").size() == 1);

  std::filesystem::remove(repo / "b.py");
  auto removed = run_incremental(opts);
  REQUIRE(removed.status == BuildStatus::Reindexed);

  auto without_b =
      snapshot_load(snapshot_path(opts.qdcg_dir, removed.snapshot_filename));
  CHECK(without_b.find_exact("b.b").empty());

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: new symbol resolves previously unresolved call") {
  auto repo =
      std::filesystem::temp_directory_path() / "qdcg-inc-sema-new-symbol";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "def call():\n"
                                  "    unknown()\n";
  std::ofstream(repo / "b.py") << "def existing():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  auto first = snapshot_load(snapshot_path(
      opts.qdcg_dir,
      Manifest(opts.qdcg_dir / "manifest.json").snapshots.front()));
  CHECK_FALSE(has_outgoing_kind(first, "a.call", EdgeKind::Calls));

  std::ofstream(repo / "b.py") << "def existing():\n"
                                  "    pass\n"
                                  "def unknown():\n"
                                  "    pass\n";

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));
  CHECK(has_edge(g, "a.call", "b.unknown", EdgeKind::Calls));

  std::filesystem::remove_all(repo);
}

TEST_CASE("build_incremental: removing a target file clears stale edges") {
  auto repo =
      std::filesystem::temp_directory_path() / "qdcg-inc-sema-remove-target";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  std::ofstream(repo / "a.py") << "from b import foo\n"
                                  "def call():\n"
                                  "    foo()\n";
  std::ofstream(repo / "b.py") << "def foo():\n"
                                  "    pass\n";

  IndexOptions opts{repo, repo / ".qdcg", ""};
  REQUIRE(run_full(opts).status == BuildStatus::Built);

  std::filesystem::remove(repo / "b.py");

  auto r = run_incremental(opts);
  REQUIRE(r.status == BuildStatus::Reindexed);

  auto g = snapshot_load(snapshot_path(opts.qdcg_dir, r.snapshot_filename));
  CHECK(g.find_exact("b.foo").empty());
  CHECK_FALSE(has_outgoing_kind(g, "a.call", EdgeKind::Calls));
  CHECK_FALSE(has_edge(g, "a.py", "b.py", EdgeKind::Imports));

  std::filesystem::remove_all(repo);
}
