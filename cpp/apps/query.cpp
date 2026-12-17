#include "core/graph.hpp"
#include "core/manifest.hpp"
#include "core/query_engine.hpp"
#include "core/snapshot.hpp"

#include <nlohmann/json.hpp>

#include <cstdlib>
#include <print>
#include <string>
#include <string_view>

using namespace qdcg::core;

namespace {

std::pair<const Graph, const QueryRequest> parse(int argc, char **argv) {
  std::filesystem::path repo = ".";
  std::filesystem::path snapshot;

  QueryRequest q;

  if (argc < 2) {
    // clang-format off
    std::println(stderr, "usage: {} [--repo PATH] [--snapshot PATH] [--op OP] [--symbol SYM] [--context N]", argv[0]);
    std::println(stderr, "\nOptions:");
    std::println(stderr, "  --repo PATH       Repository root (default: \".\")");
    std::println(stderr, "  --snapshot PATH   Explicit snapshot file. If omitted, resolved via manifest.");
    std::println(stderr, "  --op OP           Query op: find_def, find_refs, call_graph, etc.");
    std::println(stderr, "  --symbol SYM      Symbol or path argument for the op.");
    std::println(stderr, "  --context N       Snippet context lines (default: 0)");
    std::println(stderr, "  --list-queries    List available query operations and exit.");
    // clang-format on

    std::exit(2);
  }

  for (int i = 1; i < argc; i++) {
    std::string_view s = argv[i];

    if (s == "--repo" && i + 1 < argc) {
      repo = argv[++i];

      if (!std::filesystem::exists(repo)) {
        std::println(stderr, "directory \"{}\" does not exist",
                     repo.generic_string());
        std::exit(2);
      }
    }

    else if (s == "--snapshot" && i + 1 < argc) {
      snapshot = argv[++i];

      if (!std::filesystem::exists(snapshot)) {
        std::println(stderr, "snapshot \"{}\" does not exist",
                     snapshot.generic_string());
        std::exit(2);
      }
    }

    else if (s == "--op" && i + 1 < argc) {
      q.op = argv[++i];
    }

    else if (s == "--symbol" && i + 1 < argc) {
      q.symbol = argv[++i];
    }

    else if (s == "--context" && i + 1 < argc) {
      q.context = std::stoull(argv[++i]);
    }

    else {
      std::println("unknown arg: {}", s);
      std::exit(2);
    }
  }

  if (q.op.empty()) {
    std::println(stderr, "please provide op");
    std::exit(2);
  }

  if (q.symbol.empty() && q.op != "find_most_called") {
    std::println(stderr, "please provide symbol");
    std::exit(2);
  }

  if (snapshot.empty()) {
    auto qdcg_dir = repo / ".qdcg";
    Manifest m{qdcg_dir / "manifest.json"};

    if (m.snapshots.empty()) {
      std::println(stderr, "no snapshots in manifest");
      std::exit(1);
    }

    snapshot = snapshot_path(qdcg_dir, m.snapshots.front());
  }

  Graph g = snapshot_load(snapshot);

  return {g, q};
}

} // namespace

int main(int argc, char *argv[]) {
  if (argc == 2 && std::string_view(argv[1]) == "--list-queries") {
    std::println("{}", get_all_queries());
    return 0;
  }

  auto [g, q] = parse(argc, argv);

  nlohmann::ordered_json res = QueryEngine(g).exec_query(q);

  std::println("{}", res.dump(2));

  return 0;
}
