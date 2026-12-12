#include "core/indexer.hpp"
#include "core/manifest.hpp"
#include "core/snapshot.hpp"
#include "core/utils.hpp"

#include <exception>
#include <filesystem>
#include <print>
#include <string>

using namespace qdcg::core;

namespace {

struct Args {
  std::string sub;
  std::filesystem::path repo = ".";
};

Args parse(int argc, char **argv) {
  Args a;

  if (argc < 2) {
    // clang-format off
    std::println(stderr, "usage: {} <build|reindex|stats> [--repo PATH]", argv[0]);
    std::println(stderr, "\nOptions:");
    std::println(stderr, "  --repo PATH       Repository root (default: \".\")");
    // clang-format on

    std::exit(2);
  }

  a.sub = argv[1];

  for (int i = 2; i < argc; ++i) {
    std::string_view s = argv[i];

    if (s == "--repo" && i + 1 < argc) {
      a.repo = argv[++i];

      if (!std::filesystem::exists(a.repo)) {
        std::println(stderr, "directory \"{}\" does not exist",
                     a.repo.generic_string());
        std::exit(2);
      }
    }

    else {
      std::println("unknown arg: {}", s);
      std::exit(2);
    }
  }

  return a;
}

void print_warnings(const IndexResult &r) {
  for (const auto &w : r.warnings)
    std::println(stderr, "WARN: {}: {}", w.path, w.message);
}

int cmd_build(const Args &a) {
  IndexOptions opts{a.repo, a.repo / ".qdcg", utils::current_git_head(a.repo)};
  auto update = build_full(opts);
  auto r = commit_snapshot(opts, update.graph, update.result);

  if (r.status == qdcg::core::BuildStatus::Failed) {
    std::println(stderr, "build failed: {}", r.error);
    return 1;
  }

  print_warnings(r);

  if (r.status == qdcg::core::BuildStatus::Built ||
      r.status == qdcg::core::BuildStatus::BuiltWithWarnings)
    std::println("built: {}", r.snapshot_filename);

  if (r.status == qdcg::core::BuildStatus::Unchanged ||
      r.status == qdcg::core::BuildStatus::UnchangedWithWarnings)
    std::println("up-to-date: {}", r.snapshot_filename);

  return 0;
}

int cmd_stats(const Args &a) {
  auto qdcg_dir = a.repo / ".qdcg";
  Manifest m{qdcg_dir / "manifest.json"};

  if (m.snapshots.empty()) {
    std::println(stderr, "no snapshots in manifest");
    return 1;
  }

  auto sp = snapshot_path(qdcg_dir, m.snapshots.front());
  Graph g = snapshot_load(sp);

  std::println("nodes = {}, edges = {}, files = {}", g.node_count(),
               g.edge_count(), g.file_count());
  std::println("snapshot: {}", m.snapshots.front());
  std::println("git_head: {}", (m.git_head.empty() ? "(none)" : m.git_head));
  std::println("merkle: {}", m.merkle_root);
  std::println("built_at: {}", m.built_at);
  std::println("retained: {} snapshot(s)", m.snapshots.size());

  return 0;
}

int cmd_reindex(const Args &a) {
  auto repo = a.repo;
  auto qdcg_dir = repo / ".qdcg";
  auto git_head = utils::current_git_head(repo);

  qdcg::core::IndexOptions opts{
      .repo = repo, .qdcg_dir = qdcg_dir, .git_head = git_head};
  auto update = qdcg::core::build_incremental(opts);
  auto r = qdcg::core::commit_snapshot(opts, update.graph, update.result);

  if (r.status == qdcg::core::BuildStatus::Failed) {
    std::println(stderr, "reindex failed: {}", r.error);
    return 1;
  }

  print_warnings(r);

  if (r.status == qdcg::core::BuildStatus::Unchanged ||
      r.status == qdcg::core::BuildStatus::UnchangedWithWarnings) {
    std::println("up-to-date: {}", r.snapshot_filename);
    return 0;
  }

  if (r.status == qdcg::core::BuildStatus::Reindexed ||
      r.status == qdcg::core::BuildStatus::ReindexedWithWarnings)
    std::println("reindexed: {}", r.snapshot_filename);

  if (r.status == qdcg::core::BuildStatus::Built ||
      r.status == qdcg::core::BuildStatus::BuiltWithWarnings)
    std::println("built: {}", r.snapshot_filename);

  return 0;
}

} // namespace

int main(int argc, char **argv) {
  try {
    auto a = parse(argc, argv);

    if (a.sub == "build")
      return cmd_build(a);

    if (a.sub == "reindex")
      return cmd_reindex(a);

    if (a.sub == "stats")
      return cmd_stats(a);

    std::println(stderr, "unknown subcommand: {}", a.sub);

    return 1;
  }

  catch (const std::exception &e) {
    std::println(stderr, "qdcg-index: {}", e.what());
    return 1;
  }
}
