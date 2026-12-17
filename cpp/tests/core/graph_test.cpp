#include "core/graph.hpp"

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

using namespace qdcg::core;

TEST_CASE("Graph: build_indexes deduplicates edges") {
  Graph g;

  const NodeId a = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "mod.a"});
  const NodeId b = g.add_node(
      {.kind = NodeKind::Function, .name = "b", .qualified_name = "mod.b"});
  const NodeId c = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "other.a"});

  g.add_edge({.src = a, .dst = b, .kind = EdgeKind::Calls});
  g.add_edge({.src = a, .dst = b, .kind = EdgeKind::Calls}); // duplicate
  g.add_edge({.src = b, .dst = c, .kind = EdgeKind::Calls});
  g.add_edge(
      {.src = a, .dst = b, .kind = EdgeKind::References}); // different kind

  CHECK(g.edge_count() == 4);

  g.build_indexes();

  CHECK(g.edge_count() == 3);
}

TEST_CASE("Graph: CSR adjacency is correct") {
  Graph g;

  const NodeId a = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "t.a"});
  const NodeId b = g.add_node(
      {.kind = NodeKind::Function, .name = "b", .qualified_name = "t.b"});
  const NodeId c = g.add_node(
      {.kind = NodeKind::Function, .name = "c", .qualified_name = "t.b"});

  g.add_edge({.src = a, .dst = b, .kind = EdgeKind::Calls});
  g.add_edge({.src = b, .dst = c, .kind = EdgeKind::Calls});
  g.add_edge({.src = a, .dst = c, .kind = EdgeKind::References});

  g.build_indexes();

  CHECK(g.out_edges(a).size() == 2);
  CHECK(g.out_edges(b).size() == 1);
  CHECK(g.out_edges(c).size() == 0);

  CHECK(g.in_edges(a).size() == 0);
  CHECK(g.in_edges(b).size() == 1);
  CHECK(g.in_edges(c).size() == 2);
}

TEST_CASE("Graph: symbol lookup") {
  Graph g;

  const NodeId a = g.add_node({.kind = NodeKind::Function,
                               .name = "parse",
                               .qualified_name = "mod_a.parse"});
  const NodeId b = g.add_node({.kind = NodeKind::Function,
                               .name = "parse",
                               .qualified_name = "mod_b.parse"});
  const NodeId c = g.add_node({.kind = NodeKind::Function,
                               .name = "run",
                               .qualified_name = "mod_a.run"});

  g.build_indexes();

  SUBCASE("exact match on qualified name") {
    auto hits = g.find_exact("mod_a.parse");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0] == a);
  }

  SUBCASE("exact match returns empty when not found") {
    CHECK(g.find_exact("does.not.exist").empty());
  }

  SUBCASE("fuzzy match returns all candidates") {
    auto hits = g.find_fuzzy("parse");
    REQUIRE(hits.size() == 2);
    CHECK(hits[0] == a);
    CHECK(hits[1] == b);
  }

  SUBCASE("fuzzy match on unique name") {
    auto hits = g.find_fuzzy("run");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0] == c);
  }

  SUBCASE("fuzzy match returns empty when not found") {
    CHECK(g.find_fuzzy("nope").empty());
  }
}

TEST_CASE("Graph: empty graph") {
  Graph g;
  g.build_indexes();

  CHECK(g.node_count() == 0);
  CHECK(g.edge_count() == 0);
  CHECK(g.file_count() == 0);
  CHECK(g.find_exact("anything").empty());
  CHECK(g.find_fuzzy("anything").empty());
}

TEST_CASE("Graph: build_indexes is idempotent") {
  Graph g;

  const NodeId a = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "t.a"});
  const NodeId b = g.add_node(
      {.kind = NodeKind::Function, .name = "b", .qualified_name = "t.b"});
  g.add_edge({.src = a, .dst = b, .kind = EdgeKind::Calls});

  g.build_indexes();
  const auto edges_after_first = g.edge_count();
  const auto out_a_after_first = g.out_edges(a).size();

  g.build_indexes();
  CHECK(g.edge_count() == edges_after_first);
  CHECK(g.out_edges(a).size() == out_a_after_first);
}

TEST_CASE("Graph: add_node assigns sequential ids") {
  Graph g;
  const NodeId a = g.add_node({.name = "a", .qualified_name = "t.a"});
  const NodeId b = g.add_node({.name = "b", .qualified_name = "t.b"});
  const NodeId c = g.add_node({.name = "c", .qualified_name = "t.c"});

  CHECK(a != b);
  CHECK(b != c);
  CHECK(a != c);

  CHECK(g.node(a)->id == a);
  CHECK(g.node(b)->id == b);
  CHECK(g.node(c)->id == c);
}

TEST_CASE("Graph: add_file assigns sequential ids from files, not nodes") {
  Graph g;
  g.add_node({.name = "a", .qualified_name = "t.a"});
  g.add_node({.name = "b", .qualified_name = "t.b"});
  g.add_node({.name = "c", .qualified_name = "t.b"});

  const FileId f0 = g.add_file({.path = "x.py", .sha256 = "somesha"});
  const FileId f1 = g.add_file({.path = "y.py", .sha256 = "somesha"});

  CHECK(f0 == 0);
  CHECK(f1 == 1);
  CHECK(g.file(f0)->id == f0);
  CHECK(g.file(f1)->id == f1);
  CHECK(g.file(f0)->path == "x.py");
  CHECK(g.file(f1)->path == "y.py");
}

TEST_CASE("Graph: build_indexes keeps distinct edge locations") {
  Graph g;

  const NodeId a = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "mod.a"});
  const NodeId b = g.add_node(
      {.kind = NodeKind::Function, .name = "b", .qualified_name = "mod.b"});

  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 3, .column = 4}});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 3, .column = 12}});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 3, .column = 4}});

  g.build_indexes();

  REQUIRE(g.edge_count() == 2);
  CHECK(g.out_edges(a).size() == 2);
  CHECK(g.edges[0].location.line == 3);
  CHECK(g.edges[0].location.column == 4);
  CHECK(g.edges[1].location.line == 3);
  CHECK(g.edges[1].location.column == 12);
}

TEST_CASE("Graph: nodes default to unknown visibility and no modifiers") {
  Graph g;
  const NodeId a = g.add_node(
      {.kind = NodeKind::Function, .name = "a", .qualified_name = "mod.a"});

  CHECK(g.nodes[a].visibility == Visibility::Unknown);
  CHECK_FALSE(g.nodes[a].modifiers.is_static);
  CHECK_FALSE(g.nodes[a].modifiers.is_async);
  CHECK_FALSE(g.nodes[a].modifiers.is_abstract);
  CHECK_FALSE(g.nodes[a].modifiers.is_override);
  CHECK_FALSE(g.nodes[a].modifiers.is_overload);
  CHECK(g.nodes[a].decorators.empty());
}
