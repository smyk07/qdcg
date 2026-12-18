#include "core/queries/find_refs.hpp"

#include "core/queries/common.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace qdcg::core::queries {

namespace {

struct Reference {
  std::uint64_t line;
  EdgeKind kind;
  std::optional<std::string> snippet;
};

struct ReferencedFile {
  std::string file;
  std::vector<Reference> refs;
};

struct FindRefsResult {
  std::vector<ReferencedFile> referenced_files;
};

nlohmann::ordered_json to_json(const FindRefsResult &result) {
  nlohmann::ordered_json out = nlohmann::ordered_json::array();

  for (const auto &referenced_file : result.referenced_files) {
    nlohmann::ordered_json item = {
        {"file", referenced_file.file},
        {"references", nlohmann::ordered_json::array()},
    };

    for (const auto &ref : referenced_file.refs) {
      nlohmann::ordered_json ref_json = {
          {"line", ref.line},
          {"kind", qdcg::core::queries::to_json(ref.kind)},
      };

      if (ref.snippet.has_value())
        ref_json["snippet"] = *ref.snippet;

      item["references"].push_back(std::move(ref_json));
    }

    out.push_back(std::move(item));
  }

  return out;
}

} // namespace

nlohmann::ordered_json find_refs(const Graph &graph,
                                 const QueryRequest &query) {
  struct SrcRef {
    std::uint64_t line;
    EdgeKind kind;
    EdgeId edge_id;
  };

  std::unordered_map<FileId, std::vector<SrcRef>> refs_by_file;

  for (NodeId target : resolve_symbol_candidates(graph, query.symbol)) {
    const Node *target_node = graph.node(target);

    if (!target_node || target_node->kind == NodeKind::File)
      continue;

    for (EdgeId eid : graph.in_edges(target)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind == EdgeKind::Contains || edge.kind == EdgeKind::Defines ||
          edge.kind == EdgeKind::Unspecified)
        continue;

      const Node *src = graph.node(edge.src);

      if (!src)
        continue;

      refs_by_file[src->file_id].push_back(SrcRef{
          .line =
              edge.location.line != 0 ? edge.location.line : src->start_line,
          .kind = edge.kind,
          .edge_id = eid,
      });
    }
  }

  std::vector<ReferencedFile> result;
  result.reserve(refs_by_file.size());

  for (auto &[file_id, refs] : refs_by_file) {
    const FileRecord *file = graph.file(file_id);

    if (!file)
      continue;

    std::sort(refs.begin(), refs.end(),
              [](const SrcRef &a, const SrcRef &b) { return a.line < b.line; });

    std::vector<Reference> out_refs;
    out_refs.reserve(refs.size());

    for (const auto &ref : refs) {
      const Edge &edge = graph.edges[ref.edge_id];
      auto snippet =
          edge.location.line != 0
              ? get_snippet(file->path, edge, query.context)
              : get_snippet(file->path, ref.line, ref.line, query.context);

      out_refs.push_back(Reference{
          .line = ref.line,
          .kind = ref.kind,
          .snippet = std::move(snippet),
      });
    }

    result.push_back(ReferencedFile{
        .file = file->path,
        .refs = std::move(out_refs),
    });
  }

  std::sort(result.begin(), result.end(),
            [](const ReferencedFile &a, const ReferencedFile &b) {
              return a.file < b.file;
            });

  return make_success_response("find_refs",
                               to_json(FindRefsResult{std::move(result)}));
}

} // namespace qdcg::core::queries
