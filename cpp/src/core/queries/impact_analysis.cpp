#include "core/queries/impact_analysis.hpp"

#include "core/queries/common.hpp"
#include "core/queries/find_dependents.hpp"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace qdcg::core::queries {

namespace {

constexpr std::int64_t kDefaultDepth = 3;

struct FileImpact {
  std::uint64_t count = 0;
  std::int64_t max_depth = 0;
  std::set<std::string> kinds;
};

struct ModuleImporter {
  std::string file;
  std::int64_t depth = 0;
};

nlohmann::ordered_json
project_node(const nlohmann::ordered_json &node, bool with_relations,
             const nlohmann::ordered_json &relations = {}) {
  nlohmann::ordered_json out = {
      {"file", node.value("file", std::string{})},
      {"line", node.value("line", std::uint64_t{0})},
      {"end_line", node.value("end_line", std::uint64_t{0})},
      {"name", node.value("name", std::string{})},
      {"qualified_name", node.value("qualified_name", std::string{})},
      {"kind", node.value("kind", std::string{})},
  };

  if (with_relations) {
    out["depth"] = node.value("depth", std::int64_t{0});
    out["relations"] = relations;
  }

  return out;
}

void sort_nodes(nlohmann::ordered_json &nodes) {
  std::sort(
      nodes.begin(), nodes.end(),
      [](const nlohmann::ordered_json &a, const nlohmann::ordered_json &b) {
        if (a["depth"] != b["depth"])
          return a["depth"].get<std::int64_t>() <
                 b["depth"].get<std::int64_t>();
        if (a["file"] != b["file"])
          return a["file"].get<std::string>() < b["file"].get<std::string>();
        if (a["line"] != b["line"])
          return a["line"].get<std::uint64_t>() <
                 b["line"].get<std::uint64_t>();
        return a["qualified_name"].get<std::string>() <
               b["qualified_name"].get<std::string>();
      });
}

} // namespace

nlohmann::ordered_json impact_analysis(const Graph &graph,
                                       const QueryRequest &query) {
  QueryRequest subquery = query;
  subquery.op = "find_dependents";

  auto dependents = find_dependents(graph, subquery);

  if (!dependents.value("status", false))
    return make_error_response(
        "impact_analysis",
        dependents.value("error", std::string{"impact analysis failed"}));

  const auto &results = dependents.at("results");
  const auto &dep_nodes = results.at("nodes");
  const auto &dep_edges = results.at("edges");

  std::unordered_map<std::uint64_t, const nlohmann::ordered_json *> by_id;
  by_id.reserve(dep_nodes.size());

  for (const auto &node : dep_nodes)
    by_id[node.at("id").get<std::uint64_t>()] = &node;

  std::unordered_map<std::uint64_t, nlohmann::ordered_json> relations_by_src;
  std::map<std::string, std::uint64_t> edge_kind_counts;

  for (const auto &edge : dep_edges) {
    const auto src_id = edge.at("src").get<std::uint64_t>();
    const auto dst_id = edge.at("dst").get<std::uint64_t>();
    const std::string kind = edge.value("kind", std::string{});

    std::string to;
    if (auto dst_it = by_id.find(dst_id); dst_it != by_id.end())
      to = dst_it->second->value("qualified_name", std::string{});

    auto &relations = relations_by_src[src_id];
    if (!relations.is_array())
      relations = nlohmann::ordered_json::array();
    relations.push_back({
        {"kind", kind},
        {"line", edge.value("line", std::uint64_t{0})},
        {"column", edge.value("column", std::uint64_t{0})},
        {"to", to},
    });

    if (!kind.empty())
      edge_kind_counts[kind]++;
  }

  for (auto &[id, relations] : relations_by_src) {
    std::sort(
        relations.begin(), relations.end(),
        [](const nlohmann::ordered_json &a, const nlohmann::ordered_json &b) {
          if (a["line"] != b["line"])
            return a["line"].get<std::uint64_t>() <
                   b["line"].get<std::uint64_t>();
          if (a["column"] != b["column"])
            return a["column"].get<std::uint64_t>() <
                   b["column"].get<std::uint64_t>();
          if (a["kind"] != b["kind"])
            return a["kind"].get<std::string>() < b["kind"].get<std::string>();
          return a["to"].get<std::string>() < b["to"].get<std::string>();
        });
  }

  nlohmann::ordered_json targets = nlohmann::ordered_json::array();
  nlohmann::ordered_json direct = nlohmann::ordered_json::array();
  nlohmann::ordered_json transitive = nlohmann::ordered_json::array();

  for (const auto &node : dep_nodes) {
    const auto depth = node.value("depth", std::int64_t{0});
    const auto id = node.at("id").get<std::uint64_t>();

    if (depth == 0) {
      targets.push_back(project_node(node, false));
      continue;
    }

    nlohmann::ordered_json relations = nlohmann::ordered_json::array();
    if (auto it = relations_by_src.find(id); it != relations_by_src.end())
      relations = it->second;

    if (depth == 1)
      direct.push_back(project_node(node, true, relations));
    else
      transitive.push_back(project_node(node, true, relations));
  }

  sort_nodes(direct);
  sort_nodes(transitive);

  std::map<std::string, FileImpact> file_impacts;

  for (const auto *group : {&direct, &transitive}) {
    for (const auto &node : *group) {
      const std::string file = node.value("file", std::string{});
      if (file.empty())
        continue;

      auto &impact = file_impacts[file];
      impact.count++;
      impact.max_depth =
          std::max(impact.max_depth, node.at("depth").get<std::int64_t>());

      for (const auto &relation : node.at("relations"))
        impact.kinds.insert(relation.value("kind", std::string{}));
    }
  }

  nlohmann::ordered_json affected_files = nlohmann::ordered_json::array();
  for (const auto &[file, impact] : file_impacts) {
    nlohmann::ordered_json kinds = nlohmann::ordered_json::array();
    for (const auto &kind : impact.kinds) {
      if (!kind.empty())
        kinds.push_back(kind);
    }

    affected_files.push_back({
        {"file", file},
        {"count", impact.count},
        {"max_depth", impact.max_depth},
        {"kinds", std::move(kinds)},
    });
  }

  nlohmann::ordered_json edge_kinds = nlohmann::ordered_json::object();
  for (const auto &[kind, count] : edge_kind_counts)
    edge_kinds[kind] = count;

  const std::int64_t depth = query.context == 0 ? kDefaultDepth : query.context;

  std::unordered_map<std::string, FileId> files_by_path;
  files_by_path.reserve(graph.files.size());
  for (const FileRecord &file : graph.files)
    files_by_path.emplace(file.path, file.id);

  std::deque<std::pair<NodeId, std::int64_t>> importer_queue;
  std::unordered_set<NodeId> importer_visited;

  for (const auto &target : targets) {
    const std::string path = target.value("file", std::string{});
    auto it = files_by_path.find(path);

    if (it == files_by_path.end())
      continue;

    if (importer_visited.insert(it->second).second)
      importer_queue.emplace_back(it->second, 0);
  }

  std::vector<ModuleImporter> module_importers;

  while (!importer_queue.empty()) {
    auto [current, current_depth] = importer_queue.front();
    importer_queue.pop_front();

    if (current_depth >= depth)
      continue;

    for (EdgeId eid : graph.in_edges(current)) {
      const Edge &edge = graph.edges[eid];

      if (edge.kind != EdgeKind::Imports)
        continue;

      const Node *src_node = graph.node(edge.src);

      if (!src_node || src_node->kind != NodeKind::File)
        continue;

      const FileRecord *src_file = graph.file(src_node->file_id);

      if (!src_file)
        continue;

      if (!importer_visited.insert(src_node->id).second)
        continue;

      module_importers.push_back(
          ModuleImporter{.file = src_file->path, .depth = current_depth + 1});
      importer_queue.emplace_back(src_node->id, current_depth + 1);
    }
  }

  std::sort(module_importers.begin(), module_importers.end(),
            [](const ModuleImporter &a, const ModuleImporter &b) {
              if (a.depth != b.depth)
                return a.depth < b.depth;
              return a.file < b.file;
            });

  nlohmann::ordered_json module_importers_json =
      nlohmann::ordered_json::array();
  for (const auto &importer : module_importers) {
    module_importers_json.push_back({
        {"file", importer.file},
        {"depth", importer.depth},
    });
  }

  const auto direct_count = direct.size();
  const auto transitive_count = transitive.size();
  const auto file_count = file_impacts.size();
  const auto module_importer_count = module_importers_json.size();

  return make_success_response(
      "impact_analysis",
      nlohmann::ordered_json{
          {"symbol", query.symbol},
          {"depth", depth},
          {"targets", std::move(targets)},
          {"direct_dependents", std::move(direct)},
          {"transitive_dependents", std::move(transitive)},
          {"affected_files", std::move(affected_files)},
          {"module_importers", std::move(module_importers_json)},
          {"summary",
           {
               {"direct_count", direct_count},
               {"transitive_count", transitive_count},
               {"file_count", file_count},
               {"module_importer_count", module_importer_count},
               {"edge_kinds", std::move(edge_kinds)},
           }},
      });
}

} // namespace qdcg::core::queries
