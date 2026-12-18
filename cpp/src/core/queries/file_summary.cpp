#include "core/queries/file_summary.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct SummarySymbol {
  std::string file;
  std::uint64_t line;
  std::uint64_t start_line;
  std::uint64_t end_line;
  std::string name;
  std::string qualified_name;
  NodeKind kind;
  Visibility visibility;
  NodeModifiers modifiers;
  std::vector<Decorator> decorators;
};

struct SummaryImport {
  std::string file;
  std::vector<std::uint64_t> import_lines;
};

struct FileSummaryResult {
  std::string file;
  std::string name;
  std::uint64_t line_count = 0;
  std::vector<SummaryImport> imports;
  std::vector<SummarySymbol> symbols;
};

nlohmann::ordered_json to_json(const FileSummaryResult &result) {
  nlohmann::ordered_json imports = nlohmann::ordered_json::array();

  for (const auto &import : result.imports) {
    imports.push_back({
        {"file", import.file},
        {"import_lines", import.import_lines},
    });
  }

  nlohmann::ordered_json symbols = nlohmann::ordered_json::array();

  for (const auto &symbol : result.symbols) {
    symbols.push_back({
        {"file", symbol.file},
        {"line", symbol.line},
        {"start_line", symbol.start_line},
        {"end_line", symbol.end_line},
        {"name", symbol.name},
        {"qualified_name", symbol.qualified_name},
        {"kind", qdcg::core::queries::to_json(symbol.kind)},
        {"visibility", qdcg::core::queries::to_json(symbol.visibility)},
        {"modifiers", qdcg::core::queries::to_json(symbol.modifiers)},
        {"decorators", qdcg::core::queries::to_json(symbol.decorators)},
    });
  }

  return {
      {"file", result.file},
      {"name", result.name},
      {"line_count", result.line_count},
      {"imports", std::move(imports)},
      {"symbols", std::move(symbols)},
  };
}

bool is_summary_symbol_kind(NodeKind kind) {
  return kind == NodeKind::Class || kind == NodeKind::Function ||
         kind == NodeKind::Method || kind == NodeKind::Variable;
}

NodeId resolve_file_node(const Graph &graph, std::string_view symbol) {
  const std::string normalized =
      std::filesystem::path(symbol).lexically_normal().generic_string();

  for (NodeId id : graph.find_exact(normalized)) {
    const Node *node = graph.node(id);

    if (node && node->kind == NodeKind::File)
      return id;
  }

  for (NodeId id : resolve_file_candidates(graph, symbol)) {
    const Node *node = graph.node(id);

    if (node && node->kind == NodeKind::File)
      return id;
  }

  return kInvalidNodeId;
}

} // namespace

nlohmann::ordered_json file_summary(const Graph &graph,
                                    const QueryRequest &query) {
  const NodeId file_node_id = resolve_file_node(graph, query.symbol);

  if (file_node_id == kInvalidNodeId)
    return make_success_response("file_summary", to_json(FileSummaryResult{}));

  const FileRecord *file = graph.file(file_node_id);
  const Node *file_node = graph.node(file_node_id);

  if (!file || !file_node)
    return make_success_response("file_summary", to_json(FileSummaryResult{}));

  std::unordered_map<NodeId, std::size_t> import_index;
  std::vector<SummaryImport> imports;

  for (EdgeId eid : graph.out_edges(file_node_id)) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind != EdgeKind::Imports)
      continue;

    const Node *imported = graph.node(edge.dst);

    if (!imported || imported->kind != NodeKind::File)
      continue;

    const FileRecord *imported_file = graph.file(imported->file_id);

    if (!imported_file)
      continue;

    auto [it, inserted] =
        import_index.try_emplace(imported->id, imports.size());

    if (inserted)
      imports.push_back(SummaryImport{
          .file = imported_file->path,
          .import_lines = {},
      });

    if (edge.location.line != 0)
      imports[it->second].import_lines.push_back(edge.location.line);
  }

  for (auto &import : imports) {
    std::sort(import.import_lines.begin(), import.import_lines.end());
    import.import_lines.erase(
        std::unique(import.import_lines.begin(), import.import_lines.end()),
        import.import_lines.end());
  }

  std::sort(imports.begin(), imports.end(),
            [](const SummaryImport &a, const SummaryImport &b) {
              return a.file < b.file;
            });

  std::vector<SummarySymbol> symbols;

  for (EdgeId eid : graph.out_edges(file_node_id)) {
    const Edge &edge = graph.edges[eid];

    if (edge.kind != EdgeKind::Contains)
      continue;

    const Node *node = graph.node(edge.dst);

    if (!node || node->file_id != file->id ||
        !is_summary_symbol_kind(node->kind))
      continue;

    bool nested = false;

    for (EdgeId in_eid : graph.in_edges(node->id)) {
      const Edge &in_edge = graph.edges[in_eid];

      if (in_edge.kind == EdgeKind::Contains && in_edge.src != file_node_id) {
        nested = true;
        break;
      }
    }

    if (nested)
      continue;

    symbols.push_back(SummarySymbol{
        .file = file->path,
        .line = node->start_line,
        .start_line = node->start_line,
        .end_line = node->end_line,
        .name = node->name,
        .qualified_name = node->qualified_name,
        .kind = node->kind,
        .visibility = node->visibility,
        .modifiers = node->modifiers,
        .decorators = node->decorators,
    });
  }

  std::sort(symbols.begin(), symbols.end(),
            [](const SummarySymbol &a, const SummarySymbol &b) {
              if (a.start_line != b.start_line)
                return a.start_line < b.start_line;

              return a.qualified_name < b.qualified_name;
            });

  return make_success_response("file_summary",
                               to_json(FileSummaryResult{
                                   .file = file->path,
                                   .name = file_node->name,
                                   .line_count = file_node->end_line,
                                   .imports = std::move(imports),
                                   .symbols = std::move(symbols),
                               }));
}

} // namespace qdcg::core::queries
