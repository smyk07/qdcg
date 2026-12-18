#include "core/queries/find_symbols.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <regex>
#include <string>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct SymbolNode {
  std::string file;
  std::uint64_t line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
};

struct FindSymbolsResult {
  std::vector<SymbolNode> nodes;
};

nlohmann::ordered_json to_json(const FindSymbolsResult &result) {
  nlohmann::ordered_json out = {
      {"nodes", nlohmann::ordered_json::array()},
  };

  for (const auto &node : result.nodes) {
    out["nodes"].push_back({
        {"file", node.file},
        {"line", node.line},
        {"end_line", node.end_line},
        {"name", node.name},
        {"qualified_name", node.qualified_name},
        {"kind", qdcg::core::queries::to_json(node.kind)},
        {"visibility", qdcg::core::queries::to_json(node.visibility)},
        {"modifiers", qdcg::core::queries::to_json(node.modifiers)},
        {"decorators", qdcg::core::queries::to_json(node.decorators)},
    });
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_symbols(const Graph &graph,
                                    const QueryRequest &query) {
  std::regex pattern;

  try {
    pattern = std::regex(query.symbol, std::regex::ECMAScript);
  } catch (const std::regex_error &e) {
    return make_error_response("find_symbols",
                               std::string{"invalid regex: "} + e.what());
  }

  std::vector<SymbolNode> nodes;

  for (const Node &node : graph.nodes) {
    if (node.kind == NodeKind::File)
      continue;

    if (!std::regex_search(node.name, pattern))
      continue;

    const FileRecord *file = graph.file(node.file_id);

    nodes.push_back(SymbolNode{
        .file = file ? file->path : "",
        .line = node.start_line,
        .end_line = node.end_line,
        .name = node.name,
        .qualified_name = node.qualified_name,
        .kind = node.kind,
        .visibility = node.visibility,
        .modifiers = node.modifiers,
        .decorators = node.decorators,
    });
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const SymbolNode &a, const SymbolNode &b) {
              if (a.file != b.file)
                return a.file < b.file;

              if (a.line != b.line)
                return a.line < b.line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("find_symbols",
                               to_json(FindSymbolsResult{std::move(nodes)}));
}

} // namespace qdcg::core::queries
