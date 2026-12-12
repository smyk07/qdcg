#pragma once

#include "core/graph.hpp"

#include <cstdint>
#include <nlohmann/json.hpp>

namespace qdcg::core {

struct QueryRequest {
  std::string op;
  std::string symbol;
  int64_t context = 0;
};

struct QueryEngine {

private:
  const Graph &graph;

public:
  explicit QueryEngine(const Graph &graph) : graph(graph) {}

  [[nodiscard]] nlohmann::ordered_json exec_query(const QueryRequest &q) const;
};

std::string get_all_queries();

} // namespace qdcg::core
