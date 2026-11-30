#include "core/indexer.hpp"
#include "core/manifest.hpp"
#include "core/snapshot.hpp"

#include <exception>
#include <fstream>
#include <print>
#include <string>

using namespace qdcg::core;

namespace {

struct Args {
  std::string sub;
  std::filesystem::path repo = ".";
  bool verbose = false;
};

Args parse(int argc, char **argv) {
  Args a;

  if (argc < 2) {
    std::println(stderr,
                 "usage: qdcg-index <build|reindex|stats> [--repo PATH]");
    std::exit(2);
  }

  a.sub = argv[1];

  for (int i = 2; i < argc; ++i) {
    std::string s = argv[i];
    if (s == "--repo" && i + 1 < argc)
      a.repo = argv[++i];
    else if (s == "-v" || s == "--verbose")
      a.verbose = true;
    else {
      std::println("unknown agr: {}", s);
      std::exit(2);
    }
  }

  return a;
}

std::string current_git_head(const std::filesystem::path &repo) {
  auto git_dir = repo / ".git";

  std::ifstream head(git_dir / "HEAD");
  if (!head)
    return {};

  std::string line;
  std::getline(head, line);

  if (line.size() >= 40 && line.find(':') == std::string::npos) {
    return line.substr(0, 40);
  }

  constexpr std::string_view prefix = "ref: ";
  if (!line.starts_with(prefix))
    return {};

  std::string ref = line.substr(prefix.size());

  if (std::ifstream ref_file(git_dir / ref); ref_file) {
    std::string hash;
    std::getline(ref_file, hash);

    if (hash.size() >= 40)
      return hash.substr(0, 40);
  }

  if (std::ifstream packed(git_dir / "packed-refs"); packed) {
    std::string pline;

    while (std::getline(packed, pline)) {
      if (pline.size() > 41 && pline[40] == ' ' && pline.substr(41) == ref) {
        return pline.substr(0, 40);
      }
    }
  }

  return {};
}

int cmd_build(const Args &a) {
  IndexOptions opts{a.repo, a.repo / ".qdcg", current_git_head(a.repo)};
  auto r = build_full(opts);

  if (!r.ok) {
    std::println(stderr, "build failed: {}", r.error);
    return 1;
  }

  if (r.changed)
    std::println("built: {}", r.snapshot_filename);
  else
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

int cmd_reindex(const Args &) {
  std::println(stderr, "reindex: not implemented yet");
  return 1;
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

  catch (const std::exception &e) { // temporary catch-all
    std::println(stderr, "qdcg-index: {}", e.what());
    return 1;
  }
}
