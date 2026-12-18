#include "core/queries/find_def.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct Definition {
  std::string file;
  std::string name;
  std::uint64_t line;
  std::uint64_t start_line;
  std::uint64_t end_line;
  NodeKind kind;
  std::string qualified_name;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
  std::optional<std::string> snippet;
};

struct FindDefResult {
  std::vector<Definition> defs;
};

nlohmann::ordered_json to_json(const FindDefResult &result) {
  nlohmann::ordered_json out = nlohmann::ordered_json::array();

  for (const auto &definition : result.defs) {
    nlohmann::ordered_json item = {
        {"file", definition.file},
        {"name", definition.name},
        {"line", definition.line},
        {"start_line", definition.start_line},
        {"end_line", definition.end_line},
        {"kind", qdcg::core::queries::to_json(definition.kind)},
        {"qualified_name", definition.qualified_name},
        {"visibility", qdcg::core::queries::to_json(definition.visibility)},
        {"modifiers", qdcg::core::queries::to_json(definition.modifiers)},
        {"decorators", qdcg::core::queries::to_json(definition.decorators)},
    };

    if (definition.snippet.has_value())
      item.push_back({"snippet", *definition.snippet});

    out.push_back(std::move(item));
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_def(const Graph &graph, const QueryRequest &query) {
  std::vector<Definition> defs;

  for (NodeId candidate : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *node = graph.node(candidate);

    if (!node || node->kind == NodeKind::File)
      continue;

    const FileRecord *file = graph.file(node->file_id);

    if (!file)
      continue;

    defs.push_back(Definition{
        .file = file->path,
        .name = node->name,
        .line = node->start_line,
        .start_line = node->start_line,
        .end_line = node->end_line,
        .kind = node->kind,
        .qualified_name = node->qualified_name,
        .visibility = node->visibility,
        .modifiers = node->modifiers,
        .decorators = node->decorators,
        .snippet = get_snippet(file->path, *node, query.context),
    });
  }

  std::sort(defs.begin(), defs.end(), [&](const auto &a, const auto &b) {
    const bool a_exact = a.qualified_name == query.symbol;
    const bool b_exact = b.qualified_name == query.symbol;

    if (a_exact != b_exact)
      return a_exact;

    return a.qualified_name < b.qualified_name;
  });

  return make_success_response("find_def",
                               to_json(FindDefResult{std::move(defs)}));
}

} // namespace qdcg::core::queries
