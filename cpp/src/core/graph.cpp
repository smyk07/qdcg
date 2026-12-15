#include "core/graph.hpp"

#include <algorithm>
#include <cassert>
#include <cstdint>

namespace qdcg::core {

namespace {

constexpr bool same_edge(const Edge &a, const Edge &b) {
  return a.src == b.src && a.dst == b.dst && a.kind == b.kind &&
         a.location.line == b.location.line &&
         a.location.column == b.location.column;
}

constexpr bool edge_less(const Edge &a, const Edge &b) {
  if (a.src != b.src)
    return a.src < b.src;

  if (a.dst != b.dst)
    return a.dst < b.dst;

  if (a.kind != b.kind)
    return static_cast<std::uint8_t>(a.kind) <
           static_cast<std::uint8_t>(b.kind);

  if (a.location.line != b.location.line)
    return a.location.line < b.location.line;

  return a.location.column < b.location.column;
}

} // namespace

NodeId Graph::add_node(Node n) {
  n.id = nodes.size();
  nodes.push_back(std::move(n));
  return n.id;
}

EdgeId Graph::add_edge(Edge e) {
  edges.push_back(e);
  return edges.size() - 1;
}

FileId Graph::add_file(FileRecord f) {
  f.id = files.size();
  files.push_back(std::move(f));
  return f.id;
}

void Graph::build_indexes() {
  std::sort(edges.begin(), edges.end(), edge_less);
  edges.erase(std::unique(edges.begin(), edges.end(), same_edge), edges.end());

  const auto n = nodes.size();

  out_offsets.assign(n + 1, 0);

  for (const Edge &e : edges) {
    assert(e.src < n && "edge.src points at nonexistent node");
    if (e.src < n)
      out_offsets[e.src + 1]++;
  }

  for (std::uint64_t i = 0; i < n; ++i) {
    out_offsets[i + 1] += out_offsets[i];
  }

  out_edge_ids.resize(edges.size());

  {
    std::vector<std::uint64_t> cursor(out_offsets.begin(),
                                      out_offsets.end() - 1);
    for (std::uint64_t i = 0; i < edges.size(); ++i) {
      const NodeId s = edges[i].src;
      if (s < n)
        out_edge_ids[cursor[s]++] = i;
    }
  }

  in_offsets.assign(n + 1, 0);

  for (const Edge &e : edges) {
    assert(e.dst < n && "edge.dst points at nonexistent node");
    if (e.dst < n)
      in_offsets[e.dst + 1]++;
  }

  for (std::uint64_t i = 0; i < n; ++i) {
    in_offsets[i + 1] += in_offsets[i];
  }

  in_edge_ids.resize(edges.size());

  {
    std::vector<std::uint64_t> cursor(in_offsets.begin(), in_offsets.end() - 1);
    for (std::uint64_t i = 0; i < edges.size(); ++i) {
      const NodeId d = edges[i].dst;
      if (d < n)
        in_edge_ids[cursor[d]++] = i;
    }
  }

  exact_index.clear();
  fuzzy_index.clear();

  for (const Node &node : nodes) {
    if (!node.qualified_name.empty()) {
      exact_index[node.qualified_name].push_back(node.id);
    }
    if (!node.name.empty()) {
      fuzzy_index[node.name].push_back(node.id);
    }
  }

  indexes_built = true;
}

const Node *Graph::node(NodeId id) const {
  return id < nodes.size() ? &nodes[id] : nullptr;
}

const FileRecord *Graph::file(FileId id) const {
  return id < files.size() ? &files[id] : nullptr;
}

std::span<const NodeId>
Graph::find_exact(std::string_view qualified_name) const {
  assert(indexes_built && "build_indexes() not called");

  auto it = exact_index.find(std::string(qualified_name));
  if (it == exact_index.end())
    return {};

  return {it->second.data(), it->second.size()};
}

std::span<const NodeId> Graph::find_fuzzy(std::string_view name) const {
  assert(indexes_built && "build_indexes() not called");

  auto it = fuzzy_index.find(std::string(name));

  if (it == fuzzy_index.end())
    return {};

  return {it->second.data(), it->second.size()};
}

std::span<const EdgeId> Graph::out_edges(NodeId id) const {
  assert(indexes_built && "build_indexes() not called");

  if (id >= nodes.size())
    return {};

  const std::uint64_t begin = out_offsets[id];
  const std::uint64_t end = out_offsets[id + 1];
  return {out_edge_ids.data() + begin, end - begin};
}

std::span<const EdgeId> Graph::in_edges(NodeId id) const {
  assert(indexes_built && "build_indexes() not called");

  if (id >= nodes.size())
    return {};

  const std::uint64_t begin = in_offsets[id];
  const std::uint64_t end = in_offsets[id + 1];

  return {in_edge_ids.data() + begin, end - begin};
}

} // namespace qdcg::core
