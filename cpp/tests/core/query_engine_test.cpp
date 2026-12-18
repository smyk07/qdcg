#include "core/graph.hpp"
#include "core/query_engine.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace qdcg::core;

namespace {

struct Fixture {
  Graph g;
  FileId fid;
  std::vector<NodeId> nids;
};

Fixture make_single_file_graph() {
  Fixture f;
  f.fid = f.g.add_file(
      {.path = "test.py", .sha256 = "abc", .language = Lang::Python});

  f.g.add_node({.kind = NodeKind::File,
                .name = "test.py",
                .qualified_name = "test.py",
                .file_id = f.fid,
                .start_line = 1,
                .end_line = 100});

  f.nids.push_back(f.g.add_node({.kind = NodeKind::Class,
                                 .name = "Parser",
                                 .qualified_name = "test.Parser",
                                 .file_id = f.fid,
                                 .start_line = 10,
                                 .end_line = 30}));

  f.nids.push_back(f.g.add_node({.kind = NodeKind::Method,
                                 .name = "parse",
                                 .qualified_name = "test.Parser.parse",
                                 .file_id = f.fid,
                                 .start_line = 15,
                                 .end_line = 25}));

  f.nids.push_back(f.g.add_node({.kind = NodeKind::Function,
                                 .name = "main",
                                 .qualified_name = "test.main",
                                 .file_id = f.fid,
                                 .start_line = 40,
                                 .end_line = 50}));

  f.nids.push_back(f.g.add_node({.kind = NodeKind::Variable,
                                 .name = "CONFIG",
                                 .qualified_name = "test.CONFIG",
                                 .file_id = f.fid,
                                 .start_line = 5,
                                 .end_line = 5}));

  f.g.build_indexes();
  return f;
}
struct SnippetFixture {
  Graph g;
  std::filesystem::path path;

  SnippetFixture() {
    path = std::filesystem::temp_directory_path() / "qdcg-snippet-test.py";

    std::ofstream out(path);
    out << "line 1\n"
           "line 2\n"
           "line 3\n"
           "line 4\n"
           "line 5\n"
           "line 6\n"
           "line 7\n";
    out.close();

    auto fid = g.add_file(
        {.path = path.string(), .sha256 = "abc", .language = Lang::Python});

    auto target = g.add_node({.kind = NodeKind::Function,
                              .name = "target",
                              .qualified_name = "test.target",
                              .file_id = fid,
                              .start_line = 4,
                              .end_line = 4});

    auto caller = g.add_node({.kind = NodeKind::Function,
                              .name = "caller",
                              .qualified_name = "test.caller",
                              .file_id = fid,
                              .start_line = 6,
                              .end_line = 6});

    g.add_edge({.src = caller, .dst = target, .kind = EdgeKind::Calls});

    g.build_indexes();
  }

  ~SnippetFixture() { std::filesystem::remove(path); }
};
} // namespace

TEST_CASE("find_def: exact match returns one result") {
  auto [g, fid, nids] = make_single_file_graph();
  g.nodes[nids[2]].visibility = Visibility::Protected;
  g.nodes[nids[2]].modifiers = {
      .is_static = true,
      .is_async = true,
  };
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "test.main"});

  CHECK(r["status"] == true);
  REQUIRE(r["results"].size() == 1);
  CHECK(r["results"][0]["file"] == "test.py");
  CHECK(r["results"][0]["kind"] == "function");
  CHECK(r["results"][0]["qualified_name"] == "test.main");
  CHECK(r["results"][0]["start_line"] == 40);
  CHECK(r["results"][0]["end_line"] == 50);
  CHECK(r["results"][0]["visibility"] == "protected");
  REQUIRE(r["results"][0]["modifiers"].size() == 2);
  CHECK(r["results"][0]["modifiers"][0] == "static");
  CHECK(r["results"][0]["modifiers"][1] == "async");
}

TEST_CASE("find_def: fuzzy match returns all candidates") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "b.parse",
              .file_id = fid});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "parse"});

  CHECK(r["status"] == true);
  CHECK(r["results"].size() == 2);
}

TEST_CASE("find_def: exact match wins, fuzzy not included") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "x",
              .qualified_name = "x",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "x",
              .qualified_name = "a.x",
              .file_id = fid});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "x"});

  REQUIRE(r["results"].size() == 1);
  CHECK(r["results"][0]["qualified_name"] == "x");
}

TEST_CASE("find_def: exact miss falls back to fuzzy") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "x",
              .qualified_name = "a.x",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "x",
              .qualified_name = "b.x",
              .file_id = fid});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "x"});

  REQUIRE(r["results"].size() == 2);
  CHECK(r["results"][0]["qualified_name"] == "a.x");
  CHECK(r["results"][1]["qualified_name"] == "b.x");
}

TEST_CASE("find_def: unknown symbol returns empty results, status true") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "nope"});

  CHECK(r["status"] == true);
  CHECK(r["results"].is_array());
  CHECK(r["results"].empty());
}

TEST_CASE("find_def: skips file nodes") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "find_def", .symbol = "test.py"});

  CHECK(r["status"] == true);
  CHECK(r["results"].empty());
}

TEST_CASE("find_refs: context 0 uses edge default snippet") {
  SnippetFixture f;
  REQUIRE(f.g.edges.size() == 1);
  f.g.edges[0].location = {.line = 7, .column = 4};
  f.g.edges[0].default_snippet = "stored edge\n";

  QueryEngine q(f.g);

  auto r = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = 0});

  REQUIRE(r["results"].size() == 1);
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["line"] == 7);
  CHECK(r["results"][0]["references"][0]["snippet"] == "stored edge\n");

  auto none = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = -1});
  REQUIRE(none["results"][0]["references"].size() == 1);
  CHECK_FALSE(none["results"][0]["references"][0].contains("snippet"));
}

TEST_CASE("find_refs: positive context expands around edge location") {
  SnippetFixture f;
  REQUIRE(f.g.edges.size() == 1);
  f.g.edges[0].location = {.line = 6, .column = 4};
  f.g.edges[0].default_snippet = "stored edge\n";

  QueryEngine q(f.g);

  auto r = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = 1});

  REQUIRE(r["results"].size() == 1);
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["snippet"] ==
        "line 5\nline 6\nline 7\n");
}

TEST_CASE("find_refs: context -1 returns no snippet") {
  SnippetFixture f;
  QueryEngine q(f.g);

  auto r = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = -1});

  REQUIRE(r["results"].size() == 1);
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["snippet"].is_null());
}

TEST_CASE("find_refs: context 0 returns matching line only") {
  SnippetFixture f;
  QueryEngine q(f.g);

  auto r = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = 0});

  REQUIRE(r["results"].size() == 1);
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["snippet"] == "line 6\n");
}

TEST_CASE("find_refs: positive context returns surrounding lines") {
  SnippetFixture f;
  QueryEngine q(f.g);

  auto r = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "test.target", .context = 1});

  REQUIRE(r["results"].size() == 1);
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["snippet"] ==
        "line 5\nline 6\nline 7\n");
}

TEST_CASE("find_def: context behavior with stored default snippet") {
  SnippetFixture f;
  const NodeId target = f.g.find_fuzzy("target").front();
  f.g.nodes[target].default_snippet = "stored\n";

  QueryEngine q(f.g);

  auto no_snippet = q.exec_query(
      QueryRequest{.op = "find_def", .symbol = "test.target", .context = -1});
  REQUIRE(no_snippet["results"].size() == 1);
  CHECK_FALSE(no_snippet["results"][0].contains("snippet"));

  auto stored = q.exec_query(
      QueryRequest{.op = "find_def", .symbol = "test.target", .context = 0});
  REQUIRE(stored["results"].size() == 1);
  CHECK(stored["results"][0]["snippet"] == "stored\n");

  auto expanded = q.exec_query(
      QueryRequest{.op = "find_def", .symbol = "test.target", .context = 1});
  REQUIRE(expanded["results"].size() == 1);
  CHECK(expanded["results"][0]["snippet"] == "line 3\nline 4\nline 5\n");
}

TEST_CASE("find_def: unknown op returns error envelope") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "nonexistent_op", .symbol = "x"});

  CHECK(r["status"] == false);
  CHECK(r.contains("error"));
}

TEST_CASE("find_refs: returns incoming edges grouped by file") {
  Graph g;
  auto fid1 =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  auto fid2 =
      g.add_file({.path = "b.py", .sha256 = "y", .language = Lang::Python});

  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = fid1});
  auto file_b [[gnu::unused]] = g.add_node({.kind = NodeKind::File,
                                            .name = "b.py",
                                            .qualified_name = "b.py",
                                            .file_id = fid2});
  auto foo = g.add_node({.kind = NodeKind::Function,
                         .name = "foo",
                         .qualified_name = "a.foo",
                         .file_id = fid1,
                         .start_line = 10});
  auto bar = g.add_node({.kind = NodeKind::Function,
                         .name = "bar",
                         .qualified_name = "b.bar",
                         .file_id = fid2,
                         .start_line = 42});

  g.add_edge({.src = file_a, .dst = foo, .kind = EdgeKind::Contains});
  g.add_edge({.src = bar, .dst = foo, .kind = EdgeKind::Calls});

  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_refs", .symbol = "a.foo"});

  CHECK(r["status"] == true);
  REQUIRE(r["results"].size() == 1);
  CHECK(r["results"][0]["file"] == "b.py");
  REQUIRE(r["results"][0]["references"].size() == 1);
  CHECK(r["results"][0]["references"][0]["line"] == 42);
  CHECK(r["results"][0]["references"][0]["kind"] == "calls");
  CHECK(std::none_of(r["results"][0]["references"].begin(),
                     r["results"][0]["references"].end(),
                     [](const auto &e) { return e["kind"] == "contains"; }));
}

TEST_CASE("find_refs: multiple references in same file are grouped") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  auto file_node [[gnu::unused]] = g.add_node({.kind = NodeKind::File,
                                               .name = "a.py",
                                               .qualified_name = "a.py",
                                               .file_id = fid});
  auto target = g.add_node({.kind = NodeKind::Function,
                            .name = "foo",
                            .qualified_name = "a.foo",
                            .file_id = fid});
  auto c1 = g.add_node({.kind = NodeKind::Function,
                        .name = "c1",
                        .qualified_name = "a.c1",
                        .file_id = fid,
                        .start_line = 10});
  auto c2 = g.add_node({.kind = NodeKind::Function,
                        .name = "c2",
                        .qualified_name = "a.c2",
                        .file_id = fid,
                        .start_line = 20});

  g.add_edge({.src = c1, .dst = target, .kind = EdgeKind::Calls});
  g.add_edge({.src = c2, .dst = target, .kind = EdgeKind::Calls});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_refs", .symbol = "a.foo"});

  auto it = std::find_if(r["results"].begin(), r["results"].end(),
                         [](const auto &e) { return e["file"] == "a.py"; });

  REQUIRE(it != r["results"].end());
  CHECK((*it)["references"].size() == 2);

  CHECK((*it)["references"][0]["line"] == 10);
  CHECK((*it)["references"][1]["line"] == 20);
}

TEST_CASE("find_refs: no incoming edges returns empty results") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "find_refs", .symbol = "nonexistent"});

  CHECK(r["status"] == true);
  CHECK(r["results"].empty());
}

TEST_CASE("find_refs: skips file nodes as targets") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "find_refs", .symbol = "test.py"});

  CHECK(r["status"] == true);
  CHECK(r["results"].empty());
}

TEST_CASE("call_graph: direct caller and callee") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto a = g.add_node({.kind = NodeKind::Function,
                       .name = "a",
                       .qualified_name = "a.a",
                       .file_id = fid,
                       .start_line = 1,
                       .visibility = Visibility::Public,
                       .modifiers = {.is_static = true}});
  auto b = g.add_node({.kind = NodeKind::Function,
                       .name = "b",
                       .qualified_name = "a.b",
                       .file_id = fid,
                       .start_line = 10});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 5, .column = 8}});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "call_graph", .symbol = "a.a"});

  CHECK(r["status"] == true);
  CHECK(r["results"]["nodes"].size() == 2);
  CHECK(r["results"]["edges"].size() == 1);

  CHECK(r["results"]["nodes"][0]["name"] == "a");
  CHECK(r["results"]["nodes"][0]["qualified_name"] == "a.a");
  CHECK(r["results"]["nodes"][0]["visibility"] == "public");
  REQUIRE(r["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(r["results"]["nodes"][0]["modifiers"][0] == "static");
  CHECK(r["results"]["nodes"][1]["name"] == "b");
  CHECK(r["results"]["nodes"][1]["qualified_name"] == "a.b");

  CHECK(r["results"]["edges"][0]["src"] == 0);
  CHECK(r["results"]["edges"][0]["dst"] == 1);
  CHECK(r["results"]["edges"][0]["kind"] == "calls");
  CHECK(r["results"]["edges"][0]["line"] == 5);
  CHECK(r["results"]["edges"][0]["column"] == 8);
}

TEST_CASE("call_graph: diamond dedups nodes") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto A = g.add_node({.kind = NodeKind::Function,
                       .name = "A",
                       .qualified_name = "a.A",
                       .file_id = fid});
  auto B = g.add_node({.kind = NodeKind::Function,
                       .name = "B",
                       .qualified_name = "a.B",
                       .file_id = fid});
  auto C = g.add_node({.kind = NodeKind::Function,
                       .name = "C",
                       .qualified_name = "a.C",
                       .file_id = fid});
  auto D = g.add_node({.kind = NodeKind::Function,
                       .name = "D",
                       .qualified_name = "a.D",
                       .file_id = fid});

  g.add_edge({.src = A, .dst = B, .kind = EdgeKind::Calls});
  g.add_edge({.src = A, .dst = C, .kind = EdgeKind::Calls});
  g.add_edge({.src = B, .dst = D, .kind = EdgeKind::Calls});
  g.add_edge({.src = C, .dst = D, .kind = EdgeKind::Calls});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "call_graph", .symbol = "a.A"});

  CHECK(r["results"]["nodes"].size() == 4);
  CHECK(r["results"]["edges"].size() == 4);
}

TEST_CASE("call_graph: depth limit bounds traversal") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});

  std::vector<NodeId> chain;
  for (const char *name : {"A", "B", "C", "D", "E"}) {
    chain.push_back(g.add_node({.kind = NodeKind::Function,
                                .name = name,
                                .qualified_name = std::string("a.") + name,
                                .file_id = fid}));
  }
  for (std::size_t i = 0; i + 1 < chain.size(); ++i) {
    g.add_edge({.src = chain[i], .dst = chain[i + 1], .kind = EdgeKind::Calls});
  }
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(
      QueryRequest{.op = "call_graph", .symbol = "a.A", .context = 2});

  CHECK(r["results"]["nodes"].size() == 3);
  CHECK(r["results"]["edges"].size() == 2);
}

TEST_CASE("call_graph: no outgoing calls gives single node") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "call_graph", .symbol = "test.main"});

  CHECK(r["results"]["nodes"].size() == 1);
  CHECK(r["results"]["nodes"][0]["name"] == "main");
  CHECK(r["results"]["nodes"][0]["qualified_name"] == "test.main");
  CHECK(r["results"]["edges"].empty());
}

TEST_CASE("call_graph: unknown symbol returns empty") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "call_graph", .symbol = "nope"});

  CHECK(r["status"] == true);
  CHECK(r["results"]["nodes"].empty());
  CHECK(r["results"]["edges"].empty());
}

TEST_CASE("file_context: includes node visibility and modifiers") {
  auto [g, fid, nids] = make_single_file_graph();
  g.nodes[nids[2]].visibility = Visibility::Private;
  g.nodes[nids[2]].modifiers.is_async = true;

  QueryEngine q(g);
  auto r =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "test.py"});

  REQUIRE(r["results"]["nodes"].size() == 4);
  const auto &main = r["results"]["nodes"][3];
  CHECK(main["name"] == "main");
  CHECK(main["visibility"] == "private");
  REQUIRE(main["modifiers"].size() == 1);
  CHECK(main["modifiers"][0] == "async");
}

TEST_CASE("file_context: returns nodes in file, sorted by start_line") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "test.py"});

  CHECK(r["status"] == true);

  auto &nodes = r["results"]["nodes"];
  REQUIRE(nodes.size() == 4); // Parser, parse, main, CONFIG

  CHECK(nodes[0]["name"] == "CONFIG");
  CHECK(nodes[0]["qualified_name"] == "test.CONFIG");
  CHECK(nodes[0]["start_line"] == 5);
  CHECK(nodes[0]["kind"] == "variable");
  CHECK(nodes[1]["name"] == "Parser");
  CHECK(nodes[1]["qualified_name"] == "test.Parser");
  CHECK(nodes[1]["kind"] == "class");
  CHECK(nodes[2]["name"] == "parse");
  CHECK(nodes[2]["qualified_name"] == "test.Parser.parse");
  CHECK(nodes[2]["kind"] == "method");
  CHECK(nodes[3]["name"] == "main");
  CHECK(nodes[3]["qualified_name"] == "test.main");
  CHECK(nodes[3]["kind"] == "function");
}

TEST_CASE("file_context: file node not included in results") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "test.py"});
  for (const auto &n : r["results"]["nodes"]) {
    CHECK(n["kind"] != "file");
  }
}

TEST_CASE("file_context: unknown path returns empty") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(
      QueryRequest{.op = "file_context", .symbol = "nonexistent.py"});

  CHECK(r["status"] == true);
  CHECK(r["results"]["nodes"].empty());
}

TEST_CASE("file_context: empty file (only file node) returns no nodes") {
  Graph g;
  auto fid =
      g.add_file({.path = "empty.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "empty.py",
              .qualified_name = "empty.py",
              .file_id = fid});
  g.build_indexes();

  QueryEngine q(g);
  auto r =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "empty.py"});

  CHECK(r["status"] == true);
  CHECK(r["results"]["nodes"].empty());
}

TEST_CASE("file_context: multiple files are separated correctly") {
  Graph g;
  auto fid1 =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  auto fid2 =
      g.add_file({.path = "b.py", .sha256 = "y", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid1});
  g.add_node({.kind = NodeKind::File,
              .name = "b.py",
              .qualified_name = "b.py",
              .file_id = fid2});
  g.add_node({.kind = NodeKind::Function,
              .name = "fa",
              .qualified_name = "a.fa",
              .file_id = fid1,
              .start_line = 10});
  g.add_node({.kind = NodeKind::Function,
              .name = "fb",
              .qualified_name = "b.fb",
              .file_id = fid2,
              .start_line = 20});
  g.build_indexes();

  QueryEngine q(g);

  auto ra = q.exec_query(QueryRequest{.op = "file_context", .symbol = "a.py"});
  REQUIRE(ra["results"]["nodes"].size() == 1);
  CHECK(ra["results"]["nodes"][0]["name"] == "fa");
  CHECK(ra["results"]["nodes"][0]["qualified_name"] == "a.fa");

  auto rb = q.exec_query(QueryRequest{.op = "file_context", .symbol = "b.py"});
  REQUIRE(rb["results"]["nodes"].size() == 1);
  CHECK(rb["results"]["nodes"][0]["name"] == "fb");
  CHECK(rb["results"]["nodes"][0]["qualified_name"] == "b.fb");
}

TEST_CASE("QueryEngine: get_all_queries lists supported operations") {
  const std::string queries = get_all_queries();

  CHECK(queries.contains("find_def: "));
  CHECK(queries.contains("find_symbols: "));
  CHECK(queries.contains("find_decorated: "));
  CHECK(queries.contains("find_dependents: "));
  CHECK(queries.contains("find_enclosing_symbol: "));
  CHECK(queries.contains("find_most_called: "));
  CHECK(queries.contains("find_refs: "));
  CHECK(queries.contains("find_callers: "));
  CHECK(queries.contains("find_callees: "));
  CHECK(queries.contains("find_importers: "));
  CHECK(queries.contains("find_imports: "));
  CHECK(queries.contains("find_superclasses: "));
  CHECK(queries.contains("find_subclasses: "));
  CHECK(queries.contains("find_overloads: "));
  CHECK(queries.contains("find_overrides: "));
  CHECK(queries.contains("call_graph: "));
  CHECK(queries.contains("symbol_context: "));
  CHECK(queries.contains("impact_analysis: "));
  CHECK(queries.contains("file_context: "));
  CHECK(queries.contains("file_summary: "));
}

TEST_CASE("find_callers: returns direct callers") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto a = g.add_node({.kind = NodeKind::Function,
                       .name = "A",
                       .qualified_name = "a.A",
                       .file_id = fid,
                       .start_line = 1,
                       .visibility = Visibility::Public,
                       .modifiers = {.is_static = true}});
  auto b = g.add_node({.kind = NodeKind::Function,
                       .name = "B",
                       .qualified_name = "a.B",
                       .file_id = fid,
                       .start_line = 10});
  auto c = g.add_node({.kind = NodeKind::Function,
                       .name = "C",
                       .qualified_name = "a.C",
                       .file_id = fid,
                       .start_line = 20});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 5, .column = 4}});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 8, .column = 4}});
  g.add_edge({.src = c,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 15, .column = 2}});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_callers", .symbol = "a.B"});

  CHECK(r["status"] == true);
  REQUIRE(r["results"]["nodes"].size() == 2);
  CHECK(r["results"]["nodes"][0]["name"] == "A");
  CHECK(r["results"]["nodes"][0]["qualified_name"] == "a.A");
  CHECK(r["results"]["nodes"][0]["visibility"] == "public");
  REQUIRE(r["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(r["results"]["nodes"][0]["modifiers"][0] == "static");
  REQUIRE(r["results"]["nodes"][0]["call_sites"].size() == 2);
  CHECK(r["results"]["nodes"][0]["call_sites"][0]["line"] == 5);
  CHECK(r["results"]["nodes"][0]["call_sites"][0]["column"] == 4);
  CHECK(r["results"]["nodes"][0]["call_sites"][1]["line"] == 8);
  CHECK(r["results"]["nodes"][1]["name"] == "C");
  CHECK(r["results"]["nodes"][1]["qualified_name"] == "a.C");
  REQUIRE(r["results"]["nodes"][1]["call_sites"].size() == 1);
  CHECK(r["results"]["nodes"][1]["call_sites"][0]["line"] == 15);
}

TEST_CASE("find_callees: returns direct callees") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto a = g.add_node({.kind = NodeKind::Function,
                       .name = "A",
                       .qualified_name = "a.A",
                       .file_id = fid,
                       .start_line = 1});
  auto b = g.add_node({.kind = NodeKind::Function,
                       .name = "B",
                       .qualified_name = "a.B",
                       .file_id = fid,
                       .start_line = 10,
                       .visibility = Visibility::Protected,
                       .modifiers = {.is_async = true}});
  auto c = g.add_node({.kind = NodeKind::Function,
                       .name = "C",
                       .qualified_name = "a.C",
                       .file_id = fid,
                       .start_line = 20});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 5, .column = 4}});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 9, .column = 4}});
  g.add_edge({.src = a,
              .dst = c,
              .kind = EdgeKind::Calls,
              .location = {.line = 12, .column = 4}});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(QueryRequest{.op = "find_callees", .symbol = "a.A"});

  CHECK(r["status"] == true);
  REQUIRE(r["results"]["nodes"].size() == 2);
  CHECK(r["results"]["nodes"][0]["name"] == "B");
  CHECK(r["results"]["nodes"][0]["qualified_name"] == "a.B");
  CHECK(r["results"]["nodes"][0]["visibility"] == "protected");
  REQUIRE(r["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(r["results"]["nodes"][0]["modifiers"][0] == "async");
  REQUIRE(r["results"]["nodes"][0]["call_sites"].size() == 2);
  CHECK(r["results"]["nodes"][0]["call_sites"][0]["line"] == 5);
  CHECK(r["results"]["nodes"][0]["call_sites"][1]["line"] == 9);
  CHECK(r["results"]["nodes"][1]["name"] == "C");
  CHECK(r["results"]["nodes"][1]["qualified_name"] == "a.C");
  REQUIRE(r["results"]["nodes"][1]["call_sites"].size() == 1);
  CHECK(r["results"]["nodes"][1]["call_sites"][0]["line"] == 12);
}

TEST_CASE("find_callers and find_callees: unknown symbol returns empty") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto callers =
      q.exec_query(QueryRequest{.op = "find_callers", .symbol = "nope"});
  auto callees =
      q.exec_query(QueryRequest{.op = "find_callees", .symbol = "nope"});

  CHECK(callers["status"] == true);
  CHECK(callers["results"]["nodes"].empty());
  CHECK(callees["status"] == true);
  CHECK(callees["results"]["nodes"].empty());
}

TEST_CASE("find_importers and find_imports: direct file imports") {
  Graph g;
  auto a_fid =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto a = g.add_node({.kind = NodeKind::File,
                       .name = "a.py",
                       .qualified_name = "a.py",
                       .file_id = a_fid,
                       .visibility = Visibility::Public,
                       .modifiers = {.is_static = true}});
  auto b_fid =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});
  auto b = g.add_node({.kind = NodeKind::File,
                       .name = "b.py",
                       .qualified_name = "b.py",
                       .file_id = b_fid,
                       .visibility = Visibility::Protected,
                       .modifiers = {.is_async = true}});
  auto c_fid =
      g.add_file({.path = "c.py", .sha256 = "c", .language = Lang::Python});
  auto c = g.add_node({.kind = NodeKind::File,
                       .name = "c.py",
                       .qualified_name = "c.py",
                       .file_id = c_fid});

  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Imports,
              .location = {.line = 2, .column = 0}});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Imports,
              .location = {.line = 7, .column = 0}});
  g.add_edge({.src = c,
              .dst = b,
              .kind = EdgeKind::Imports,
              .location = {.line = 3, .column = 0}});
  g.build_indexes();

  QueryEngine q(g);

  auto importers =
      q.exec_query(QueryRequest{.op = "find_importers", .symbol = "b.py"});

  CHECK(importers["status"] == true);
  REQUIRE(importers["results"]["nodes"].size() == 2);
  CHECK(importers["results"]["nodes"][0]["file"] == "a.py");
  CHECK(importers["results"]["nodes"][0]["kind"] == "file");
  CHECK(importers["results"]["nodes"][0]["visibility"] == "public");
  REQUIRE(importers["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(importers["results"]["nodes"][0]["modifiers"][0] == "static");
  CHECK(importers["results"]["nodes"][0]["import_lines"].size() == 2);
  CHECK(importers["results"]["nodes"][0]["import_lines"][0] == 2);
  CHECK(importers["results"]["nodes"][0]["import_lines"][1] == 7);
  CHECK(importers["results"]["nodes"][1]["file"] == "c.py");
  CHECK(importers["results"]["nodes"][1]["import_lines"][0] == 3);

  auto imports =
      q.exec_query(QueryRequest{.op = "find_imports", .symbol = "a.py"});

  CHECK(imports["status"] == true);
  REQUIRE(imports["results"]["nodes"].size() == 1);
  CHECK(imports["results"]["nodes"][0]["file"] == "b.py");
  CHECK(imports["results"]["nodes"][0]["qualified_name"] == "b.py");
  CHECK(imports["results"]["nodes"][0]["visibility"] == "protected");
  REQUIRE(imports["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(imports["results"]["nodes"][0]["modifiers"][0] == "async");
  CHECK(imports["results"]["nodes"][0]["import_lines"].size() == 2);
  CHECK(imports["results"]["nodes"][0]["import_lines"][0] == 2);
  CHECK(imports["results"]["nodes"][0]["import_lines"][1] == 7);
}

TEST_CASE("find_importers and find_imports: resolve module names") {
  Graph g;
  auto base_fid = g.add_file(
      {.path = "pkg/base.py", .sha256 = "base", .language = Lang::Python});
  auto base = g.add_node({.kind = NodeKind::File,
                          .name = "base.py",
                          .qualified_name = "pkg/base.py",
                          .file_id = base_fid});
  auto app_fid =
      g.add_file({.path = "app.py", .sha256 = "app", .language = Lang::Python});
  auto app = g.add_node({.kind = NodeKind::File,
                         .name = "app.py",
                         .qualified_name = "app.py",
                         .file_id = app_fid});

  g.add_edge({.src = app, .dst = base, .kind = EdgeKind::Imports});
  g.build_indexes();

  QueryEngine q(g);

  auto importers =
      q.exec_query(QueryRequest{.op = "find_importers", .symbol = "pkg.base"});
  REQUIRE(importers["results"]["nodes"].size() == 1);
  CHECK(importers["results"]["nodes"][0]["file"] == "app.py");

  auto imports =
      q.exec_query(QueryRequest{.op = "find_imports", .symbol = "app"});
  REQUIRE(imports["results"]["nodes"].size() == 1);
  CHECK(imports["results"]["nodes"][0]["file"] == "pkg/base.py");
}

TEST_CASE("find_importers and find_imports: unknown symbols return empty") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto importers =
      q.exec_query(QueryRequest{.op = "find_importers", .symbol = "nope"});
  auto imports =
      q.exec_query(QueryRequest{.op = "find_imports", .symbol = "nope"});

  CHECK(importers["status"] == true);
  CHECK(importers["results"]["nodes"].empty());
  CHECK(imports["status"] == true);
  CHECK(imports["results"]["nodes"].empty());
}

TEST_CASE("find_superclasses: returns direct superclasses") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto base = g.add_node({.kind = NodeKind::Class,
                          .name = "Base",
                          .qualified_name = "a.Base",
                          .file_id = fid,
                          .start_line = 1,
                          .visibility = Visibility::Public,
                          .modifiers = {.is_abstract = true}});
  auto mid = g.add_node({.kind = NodeKind::Class,
                         .name = "Mid",
                         .qualified_name = "a.Mid",
                         .file_id = fid,
                         .start_line = 10});
  auto child = g.add_node({.kind = NodeKind::Class,
                           .name = "Child",
                           .qualified_name = "a.Child",
                           .file_id = fid,
                           .start_line = 20});
  g.add_edge({.src = mid,
              .dst = base,
              .kind = EdgeKind::Inherits,
              .location = {.line = 10, .column = 10}});
  g.add_edge({.src = child,
              .dst = mid,
              .kind = EdgeKind::Inherits,
              .location = {.line = 20, .column = 12}});
  g.build_indexes();

  QueryEngine q(g);

  auto mid_super =
      q.exec_query(QueryRequest{.op = "find_superclasses", .symbol = "a.Mid"});
  CHECK(mid_super["status"] == true);
  REQUIRE(mid_super["results"]["nodes"].size() == 1);
  CHECK(mid_super["results"]["nodes"][0]["name"] == "Base");
  CHECK(mid_super["results"]["nodes"][0]["qualified_name"] == "a.Base");
  CHECK(mid_super["results"]["nodes"][0]["visibility"] == "public");
  REQUIRE(mid_super["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(mid_super["results"]["nodes"][0]["modifiers"][0] == "abstract");
  CHECK(mid_super["results"]["nodes"][0]["base_lines"][0] == 10);

  auto child_super = q.exec_query(
      QueryRequest{.op = "find_superclasses", .symbol = "a.Child"});
  REQUIRE(child_super["results"]["nodes"].size() == 1);
  CHECK(child_super["results"]["nodes"][0]["name"] == "Mid");
  CHECK(child_super["results"]["nodes"][0]["base_lines"][0] == 20);

  auto base_super =
      q.exec_query(QueryRequest{.op = "find_superclasses", .symbol = "a.Base"});
  CHECK(base_super["results"]["nodes"].empty());
}

TEST_CASE("find_subclasses: returns only direct subclasses") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  auto base = g.add_node({.kind = NodeKind::Class,
                          .name = "Base",
                          .qualified_name = "a.Base",
                          .file_id = fid,
                          .start_line = 1});
  auto mid = g.add_node({.kind = NodeKind::Class,
                         .name = "Mid",
                         .qualified_name = "a.Mid",
                         .file_id = fid,
                         .start_line = 10,
                         .visibility = Visibility::Protected,
                         .modifiers = {.is_override = true}});
  auto child = g.add_node({.kind = NodeKind::Class,
                           .name = "Child",
                           .qualified_name = "a.Child",
                           .file_id = fid,
                           .start_line = 20});
  auto other = g.add_node({.kind = NodeKind::Class,
                           .name = "Other",
                           .qualified_name = "a.Other",
                           .file_id = fid,
                           .start_line = 30});
  g.add_edge({.src = mid,
              .dst = base,
              .kind = EdgeKind::Inherits,
              .location = {.line = 10, .column = 10}});
  g.add_edge({.src = child,
              .dst = mid,
              .kind = EdgeKind::Inherits,
              .location = {.line = 20, .column = 12}});
  g.add_edge({.src = other,
              .dst = base,
              .kind = EdgeKind::Inherits,
              .location = {.line = 30, .column = 14}});
  g.build_indexes();

  QueryEngine q(g);

  auto base_sub =
      q.exec_query(QueryRequest{.op = "find_subclasses", .symbol = "a.Base"});
  CHECK(base_sub["status"] == true);
  REQUIRE(base_sub["results"]["nodes"].size() == 2);
  CHECK(base_sub["results"]["nodes"][0]["name"] == "Mid");
  CHECK(base_sub["results"]["nodes"][0]["visibility"] == "protected");
  REQUIRE(base_sub["results"]["nodes"][0]["modifiers"].size() == 1);
  CHECK(base_sub["results"]["nodes"][0]["modifiers"][0] == "override");
  CHECK(base_sub["results"]["nodes"][0]["base_lines"][0] == 10);
  CHECK(base_sub["results"]["nodes"][1]["name"] == "Other");
  CHECK(base_sub["results"]["nodes"][1]["base_lines"][0] == 30);

  auto mid_sub =
      q.exec_query(QueryRequest{.op = "find_subclasses", .symbol = "a.Mid"});
  REQUIRE(mid_sub["results"]["nodes"].size() == 1);
  CHECK(mid_sub["results"]["nodes"][0]["name"] == "Child");
  CHECK(mid_sub["results"]["nodes"][0]["base_lines"][0] == 20);

  auto child_sub =
      q.exec_query(QueryRequest{.op = "find_subclasses", .symbol = "a.Child"});
  CHECK(child_sub["results"]["nodes"].empty());
}

TEST_CASE(
    "find_superclasses and find_subclasses: unknown or non-class is empty") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto super =
      q.exec_query(QueryRequest{.op = "find_superclasses", .symbol = "nope"});
  auto sub =
      q.exec_query(QueryRequest{.op = "find_subclasses", .symbol = "nope"});

  CHECK(super["status"] == true);
  CHECK(super["results"]["nodes"].empty());
  CHECK(sub["status"] == true);
  CHECK(sub["results"]["nodes"].empty());

  auto function_super = q.exec_query(
      QueryRequest{.op = "find_superclasses", .symbol = "test.main"});
  CHECK(function_super["results"]["nodes"].empty());
}

TEST_CASE("find_overloads: returns overload declarations and implementation") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 1,
              .visibility = Visibility::Public,
              .modifiers = {.is_overload = true}});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 5,
              .modifiers = {.is_overload = true}});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 9});
  g.add_node({.kind = NodeKind::Function,
              .name = "regular",
              .qualified_name = "a.regular",
              .file_id = fid,
              .start_line = 13});
  g.build_indexes();

  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "find_overloads", .symbol = "a.parse"});
  CHECK(r["status"] == true);
  REQUIRE(r["results"]["nodes"].size() == 3);
  CHECK(r["results"]["nodes"][0]["name"] == "parse");
  CHECK(r["results"]["nodes"][0]["role"] == "overload");
  CHECK(r["results"]["nodes"][0]["visibility"] == "public");
  CHECK(r["results"]["nodes"][1]["role"] == "overload");
  CHECK(r["results"]["nodes"][2]["role"] == "implementation");

  auto regular =
      q.exec_query(QueryRequest{.op = "find_overloads", .symbol = "a.regular"});
  CHECK(regular["results"]["nodes"].empty());
}

TEST_CASE(
    "find_overloads: duplicate defs without overload marker are ignored") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 1});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 5});
  g.build_indexes();

  QueryEngine q(g);
  auto r =
      q.exec_query(QueryRequest{.op = "find_overloads", .symbol = "a.parse"});
  CHECK(r["results"]["nodes"].empty());
}

TEST_CASE("find_overrides: returns overridden methods in ancestor classes") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});

  auto base = g.add_node({.kind = NodeKind::Class,
                          .name = "Base",
                          .qualified_name = "a.Base",
                          .file_id = fid,
                          .start_line = 1});
  auto base_m = g.add_node({.kind = NodeKind::Method,
                            .name = "m",
                            .qualified_name = "a.Base.m",
                            .file_id = fid,
                            .start_line = 2,
                            .visibility = Visibility::Protected});
  auto mid = g.add_node({.kind = NodeKind::Class,
                         .name = "Mid",
                         .qualified_name = "a.Mid",
                         .file_id = fid,
                         .start_line = 10});
  auto mid_m = g.add_node({.kind = NodeKind::Method,
                           .name = "m",
                           .qualified_name = "a.Mid.m",
                           .file_id = fid,
                           .start_line = 11});
  auto child = g.add_node({.kind = NodeKind::Class,
                           .name = "Child",
                           .qualified_name = "a.Child",
                           .file_id = fid,
                           .start_line = 20});
  auto child_m = g.add_node({.kind = NodeKind::Method,
                             .name = "m",
                             .qualified_name = "a.Child.m",
                             .file_id = fid,
                             .start_line = 21});
  auto other = g.add_node({.kind = NodeKind::Class,
                           .name = "Other",
                           .qualified_name = "a.Other",
                           .file_id = fid,
                           .start_line = 30});
  auto other_m = g.add_node({.kind = NodeKind::Method,
                             .name = "m",
                             .qualified_name = "a.Other.m",
                             .file_id = fid,
                             .start_line = 31});

  g.add_edge({.src = base, .dst = base_m, .kind = EdgeKind::Contains});
  g.add_edge({.src = mid, .dst = mid_m, .kind = EdgeKind::Contains});
  g.add_edge({.src = child, .dst = child_m, .kind = EdgeKind::Contains});
  g.add_edge({.src = other, .dst = other_m, .kind = EdgeKind::Contains});
  g.add_edge({.src = mid, .dst = base, .kind = EdgeKind::Inherits});
  g.add_edge({.src = child, .dst = mid, .kind = EdgeKind::Inherits});
  g.build_indexes();

  QueryEngine q(g);

  auto r =
      q.exec_query(QueryRequest{.op = "find_overrides", .symbol = "a.Child.m"});
  CHECK(r["status"] == true);
  REQUIRE(r["results"]["nodes"].size() == 2);
  CHECK(r["results"]["nodes"][0]["qualified_name"] == "a.Base.m");
  CHECK(r["results"]["nodes"][0]["visibility"] == "protected");
  CHECK(r["results"]["nodes"][1]["qualified_name"] == "a.Mid.m");

  auto none =
      q.exec_query(QueryRequest{.op = "find_overrides", .symbol = "a.Base.m"});
  CHECK(none["results"]["nodes"].empty());

  auto other_none =
      q.exec_query(QueryRequest{.op = "find_overrides", .symbol = "a.Other.m"});
  CHECK(other_none["results"]["nodes"].empty());
}

TEST_CASE(
    "symbol_context: bundles definitions, graph neighbors, and snippets") {
  Graph g;
  auto a_fid =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto b_fid =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});

  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = a_fid});
  auto file_b = g.add_node({.kind = NodeKind::File,
                            .name = "b.py",
                            .qualified_name = "b.py",
                            .file_id = b_fid});
  auto target = g.add_node({.kind = NodeKind::Function,
                            .name = "target",
                            .qualified_name = "a.target",
                            .file_id = a_fid,
                            .start_line = 4,
                            .end_line = 4,
                            .default_snippet = "def target():\n",
                            .visibility = Visibility::Public,
                            .modifiers = {.is_async = true}});
  auto caller = g.add_node({.kind = NodeKind::Function,
                            .name = "caller",
                            .qualified_name = "a.caller",
                            .file_id = a_fid,
                            .start_line = 8,
                            .end_line = 10});
  auto helper = g.add_node({.kind = NodeKind::Function,
                            .name = "helper",
                            .qualified_name = "a.helper",
                            .file_id = a_fid,
                            .start_line = 14,
                            .end_line = 16});

  g.add_edge({.src = caller,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 9, .column = 4},
              .default_snippet = "    target()\n"});
  g.add_edge({.src = target,
              .dst = helper,
              .kind = EdgeKind::Calls,
              .location = {.line = 5, .column = 4}});
  g.add_edge({.src = file_a, .dst = file_b, .kind = EdgeKind::Imports});
  g.add_edge({.src = file_a, .dst = target, .kind = EdgeKind::Contains});
  g.build_indexes();

  QueryEngine q(g);
  auto r = q.exec_query(
      QueryRequest{.op = "symbol_context", .symbol = "a.target", .context = 0});

  CHECK(r["status"] == true);
  CHECK(r["results"]["symbol"] == "a.target");

  REQUIRE(r["results"]["definitions"].size() == 1);
  CHECK(r["results"]["definitions"][0]["qualified_name"] == "a.target");
  CHECK(r["results"]["definitions"][0]["snippet"] == "def target():\n");
  CHECK(r["results"]["definitions"][0]["visibility"] == "public");
  REQUIRE(r["results"]["definitions"][0]["modifiers"].size() == 1);
  CHECK(r["results"]["definitions"][0]["modifiers"][0] == "async");

  REQUIRE(r["results"]["references"].size() == 1);
  CHECK(r["results"]["references"][0]["file"] == "a.py");
  REQUIRE(r["results"]["references"][0]["references"].size() == 1);
  CHECK(r["results"]["references"][0]["references"][0]["line"] == 9);
  CHECK(r["results"]["references"][0]["references"][0]["snippet"] ==
        "    target()\n");

  REQUIRE(r["results"]["callers"].size() == 1);
  CHECK(r["results"]["callers"][0]["qualified_name"] == "a.caller");
  CHECK(r["results"]["callers"][0]["call_sites"][0]["line"] == 9);

  REQUIRE(r["results"]["callees"].size() == 1);
  CHECK(r["results"]["callees"][0]["qualified_name"] == "a.helper");

  REQUIRE(r["results"]["imports"].size() == 1);
  CHECK(r["results"]["imports"][0]["file"] == "b.py");
  CHECK(r["results"]["importers"].empty());
  CHECK(r["results"]["superclasses"].empty());
  CHECK(r["results"]["subclasses"].empty());
  CHECK(r["results"]["overrides"].empty());
  CHECK(r["results"]["overloads"].empty());
}

TEST_CASE("symbol_context: unknown symbol returns empty sections") {
  auto [g, fid, nids] = make_single_file_graph();
  QueryEngine q(g);

  auto r = q.exec_query(QueryRequest{.op = "symbol_context", .symbol = "nope"});

  CHECK(r["status"] == true);
  CHECK(r["results"]["definitions"].empty());
  CHECK(r["results"]["references"].empty());
  CHECK(r["results"]["callers"].empty());
  CHECK(r["results"]["callees"].empty());
  CHECK(r["results"]["imports"].empty());
  CHECK(r["results"]["importers"].empty());
  CHECK(r["results"]["superclasses"].empty());
  CHECK(r["results"]["subclasses"].empty());
  CHECK(r["results"]["overrides"].empty());
  CHECK(r["results"]["overloads"].empty());
}

TEST_CASE("find_symbols: regex matches symbol names") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid});
  g.add_node({.kind = NodeKind::Function,
              .name = "parse",
              .qualified_name = "a.parse",
              .file_id = fid,
              .start_line = 1,
              .visibility = Visibility::Public,
              .modifiers = {.is_async = true}});
  g.add_node({.kind = NodeKind::Class,
              .name = "Parser",
              .qualified_name = "a.Parser",
              .file_id = fid,
              .start_line = 10});
  g.add_node({.kind = NodeKind::Method,
              .name = "parse",
              .qualified_name = "a.Parser.parse",
              .file_id = fid,
              .start_line = 11});
  g.add_node({.kind = NodeKind::Variable,
              .name = "value",
              .qualified_name = "a.value",
              .file_id = fid,
              .start_line = 20});
  g.build_indexes();

  QueryEngine q(g);

  auto by_name =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "parse"});
  CHECK(by_name["status"] == true);
  REQUIRE(by_name["results"]["nodes"].size() == 2);
  CHECK(by_name["results"]["nodes"][0]["name"] == "parse");
  CHECK(by_name["results"]["nodes"][0]["qualified_name"] == "a.parse");
  CHECK(by_name["results"]["nodes"][0]["visibility"] == "public");
  CHECK(by_name["results"]["nodes"][0]["modifiers"][0] == "async");
  CHECK(by_name["results"]["nodes"][1]["qualified_name"] == "a.Parser.parse");

  auto by_class_name =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^Parser$"});
  REQUIRE(by_class_name["results"]["nodes"].size() == 1);
  CHECK(by_class_name["results"]["nodes"][0]["name"] == "Parser");

  auto by_qualified_only =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^a\\.Parser"});
  CHECK(by_qualified_only["results"]["nodes"].empty());

  auto file_only =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "a\\.py"});
  CHECK(file_only["results"]["nodes"].empty());

  auto invalid =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "["});
  CHECK(invalid["status"] == false);
  CHECK(invalid["error"].get<std::string>().starts_with("invalid regex: "));
}

TEST_CASE("find_enclosing_symbol: returns the innermost containing symbol") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "x", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid,
              .start_line = 1,
              .end_line = 50});
  g.add_node({.kind = NodeKind::Class,
              .name = "Outer",
              .qualified_name = "a.Outer",
              .file_id = fid,
              .start_line = 1,
              .end_line = 40});
  g.add_node({.kind = NodeKind::Class,
              .name = "Inner",
              .qualified_name = "a.Outer.Inner",
              .file_id = fid,
              .start_line = 10,
              .end_line = 25});
  g.add_node({.kind = NodeKind::Method,
              .name = "parse",
              .qualified_name = "a.Outer.Inner.parse",
              .file_id = fid,
              .start_line = 12,
              .end_line = 20,
              .default_snippet = "    def parse(self):\n",
              .visibility = Visibility::Public,
              .modifiers = {.is_async = true}});
  g.add_node({.kind = NodeKind::Parameter,
              .name = "self",
              .qualified_name = "a.Outer.Inner.parse.self",
              .file_id = fid,
              .start_line = 12,
              .end_line = 12});
  g.add_node({.kind = NodeKind::Function,
              .name = "helper",
              .qualified_name = "a.helper",
              .file_id = fid,
              .start_line = 30,
              .end_line = 35});
  g.build_indexes();

  QueryEngine q(g);

  auto in_method = q.exec_query(QueryRequest{
      .op = "find_enclosing_symbol", .symbol = "a.py:14", .context = 0});
  CHECK(in_method["status"] == true);
  REQUIRE(in_method["results"]["nodes"].size() == 1);
  const auto &method = in_method["results"]["nodes"][0];
  CHECK(method["file"] == "a.py");
  CHECK(method["start_line"] == 12);
  CHECK(method["end_line"] == 20);
  CHECK(method["name"] == "parse");
  CHECK(method["qualified_name"] == "a.Outer.Inner.parse");
  CHECK(method["kind"] == "method");
  CHECK(method["visibility"] == "public");
  CHECK(method["modifiers"][0] == "async");
  CHECK(method["snippet"] == "    def parse(self):\n");

  auto no_snippet = q.exec_query(QueryRequest{
      .op = "find_enclosing_symbol", .symbol = "a.py:14", .context = -1});
  REQUIRE(no_snippet["results"]["nodes"].size() == 1);
  CHECK_FALSE(no_snippet["results"]["nodes"][0].contains("snippet"));

  auto in_inner = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "a.py:11"});
  REQUIRE(in_inner["results"]["nodes"].size() == 1);
  CHECK(in_inner["results"]["nodes"][0]["qualified_name"] == "a.Outer.Inner");

  auto in_helper = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "a.py:32"});
  REQUIRE(in_helper["results"]["nodes"].size() == 1);
  CHECK(in_helper["results"]["nodes"][0]["qualified_name"] == "a.helper");

  auto in_outer = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "a.py:39"});
  REQUIRE(in_outer["results"]["nodes"].size() == 1);
  CHECK(in_outer["results"]["nodes"][0]["qualified_name"] == "a.Outer");

  auto normalized = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "./a.py:14"});
  REQUIRE(normalized["results"]["nodes"].size() == 1);
  CHECK(normalized["results"]["nodes"][0]["qualified_name"] ==
        "a.Outer.Inner.parse");

  auto outside = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "a.py:50"});
  CHECK(outside["status"] == true);
  CHECK(outside["results"]["nodes"].empty());

  auto unknown_file = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "nope.py:3"});
  CHECK(unknown_file["status"] == true);
  CHECK(unknown_file["results"]["nodes"].empty());

  for (const char *bad : {"a.py", "a.py:x", "a.py:0", ":12"}) {
    auto invalid = q.exec_query(
        QueryRequest{.op = "find_enclosing_symbol", .symbol = bad});
    CHECK(invalid["status"] == false);
    CHECK(invalid["error"] == "expected <path>:<line>");
  }
}

TEST_CASE("find_most_called: ranks by call sites and distinct callers") {
  Graph g;
  auto fid_a =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto fid_b =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});

  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid_a,
              .start_line = 1,
              .end_line = 100});
  g.add_node({.kind = NodeKind::File,
              .name = "b.py",
              .qualified_name = "b.py",
              .file_id = fid_b,
              .start_line = 1,
              .end_line = 100});

  auto callee_a = g.add_node({.kind = NodeKind::Function,
                              .name = "callee_a",
                              .qualified_name = "a.callee_a",
                              .file_id = fid_a,
                              .start_line = 10,
                              .visibility = Visibility::Public,
                              .modifiers = {.is_async = true}});
  auto callee_b = g.add_node({.kind = NodeKind::Function,
                              .name = "callee_b",
                              .qualified_name = "a.callee_b",
                              .file_id = fid_a,
                              .start_line = 20});
  auto caller1 = g.add_node({.kind = NodeKind::Function,
                             .name = "caller1",
                             .qualified_name = "a.caller1",
                             .file_id = fid_a,
                             .start_line = 30});
  auto caller2 = g.add_node({.kind = NodeKind::Function,
                             .name = "caller2",
                             .qualified_name = "a.caller2",
                             .file_id = fid_a,
                             .start_line = 40});
  auto recursive = g.add_node({.kind = NodeKind::Function,
                               .name = "recursive",
                               .qualified_name = "a.recursive",
                               .file_id = fid_a,
                               .start_line = 50});
  auto other = g.add_node({.kind = NodeKind::Function,
                           .name = "other",
                           .qualified_name = "b.other",
                           .file_id = fid_b,
                           .start_line = 10});
  auto caller_b = g.add_node({.kind = NodeKind::Function,
                              .name = "caller_b",
                              .qualified_name = "b.caller_b",
                              .file_id = fid_b,
                              .start_line = 20});

  const auto add_call = [&](NodeId src, NodeId dst, std::uint64_t line) {
    g.add_edge({.src = src,
                .dst = dst,
                .kind = EdgeKind::Calls,
                .location = {.line = line, .column = 1}});
  };

  add_call(caller1, callee_a, 31);
  add_call(caller1, callee_a, 32);
  add_call(caller2, callee_a, 41);
  add_call(caller1, callee_b, 33);
  add_call(caller_b, callee_a, 23);
  add_call(caller_b, other, 21);
  add_call(caller_b, other, 22);
  add_call(callee_b, callee_b, 21);
  add_call(recursive, recursive, 51);

  g.build_indexes();

  QueryEngine q(g);

  auto global =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "*"});
  CHECK(global["status"] == true);
  REQUIRE(global["results"]["nodes"].size() == 3);
  const auto &ranked = global["results"]["nodes"];
  CHECK(ranked[0]["qualified_name"] == "a.callee_a");
  CHECK(ranked[0]["call_count"] == 4);
  CHECK(ranked[0]["caller_count"] == 3);
  CHECK(ranked[0]["file"] == "a.py");
  CHECK(ranked[0]["line"] == 10);
  CHECK(ranked[0]["name"] == "callee_a");
  CHECK(ranked[0]["kind"] == "function");
  CHECK(ranked[0]["visibility"] == "public");
  CHECK(ranked[0]["modifiers"][0] == "async");
  CHECK(ranked[1]["qualified_name"] == "b.other");
  CHECK(ranked[1]["call_count"] == 2);
  CHECK(ranked[1]["caller_count"] == 1);
  CHECK(ranked[2]["qualified_name"] == "a.callee_b");
  CHECK(ranked[2]["call_count"] == 1);
  CHECK(ranked[2]["caller_count"] == 1);

  auto empty_scope =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = ""});
  REQUIRE(empty_scope["results"]["nodes"].size() == 3);

  auto top_two = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = "*", .context = 2});
  REQUIRE(top_two["results"]["nodes"].size() == 2);
  CHECK(top_two["results"]["nodes"][0]["qualified_name"] == "a.callee_a");
  CHECK(top_two["results"]["nodes"][1]["qualified_name"] == "b.other");

  auto file_scope =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "a.py"});
  REQUIRE(file_scope["results"]["nodes"].size() == 2);
  CHECK(file_scope["results"]["nodes"][0]["qualified_name"] == "a.callee_a");
  CHECK(file_scope["results"]["nodes"][1]["qualified_name"] == "a.callee_b");

  auto normalized_scope =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "./a.py"});
  REQUIRE(normalized_scope["results"]["nodes"].size() == 2);

  auto module_scope =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "b"});
  REQUIRE(module_scope["results"]["nodes"].size() == 1);
  CHECK(module_scope["results"]["nodes"][0]["qualified_name"] == "b.other");

  auto scoped_limit = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = "a.py", .context = 1});
  REQUIRE(scoped_limit["results"]["nodes"].size() == 1);
  CHECK(scoped_limit["results"]["nodes"][0]["qualified_name"] == "a.callee_a");

  auto unknown_scope =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "nope"});
  CHECK(unknown_scope["status"] == true);
  CHECK(unknown_scope["results"]["nodes"].empty());

  auto negative = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = "*", .context = -1});
  CHECK(negative["status"] == false);
  CHECK(negative["error"] == "context must be non-negative");
}

TEST_CASE("find_most_called: directory scopes include all files beneath path") {
  Graph g;
  auto fid_init = g.add_file(
      {.path = "pkg/__init__.py", .sha256 = "1", .language = Lang::Python});
  auto fid_mod = g.add_file(
      {.path = "pkg/mod.py", .sha256 = "2", .language = Lang::Python});
  auto fid_deep = g.add_file(
      {.path = "pkg/sub/deep.py", .sha256 = "3", .language = Lang::Python});
  auto fid_other =
      g.add_file({.path = "other.py", .sha256 = "4", .language = Lang::Python});

  for (const auto &[name, fid] : std::vector<std::pair<std::string, FileId>>{
           {"pkg/__init__.py", fid_init},
           {"pkg/mod.py", fid_mod},
           {"pkg/sub/deep.py", fid_deep},
           {"other.py", fid_other}}) {
    g.add_node({.kind = NodeKind::File,
                .name = name,
                .qualified_name = name,
                .file_id = fid});
  }

  auto init_target = g.add_node({.kind = NodeKind::Function,
                                 .name = "init_target",
                                 .qualified_name = "pkg.init_target",
                                 .file_id = fid_init,
                                 .start_line = 1});
  auto mod_target = g.add_node({.kind = NodeKind::Function,
                                .name = "mod_target",
                                .qualified_name = "pkg.mod.mod_target",
                                .file_id = fid_mod,
                                .start_line = 1});
  auto deep_target = g.add_node({.kind = NodeKind::Function,
                                 .name = "deep_target",
                                 .qualified_name = "pkg.sub.deep.deep_target",
                                 .file_id = fid_deep,
                                 .start_line = 1});
  auto other_target = g.add_node({.kind = NodeKind::Function,
                                  .name = "other_target",
                                  .qualified_name = "other.other_target",
                                  .file_id = fid_other,
                                  .start_line = 1});
  auto caller = g.add_node({.kind = NodeKind::Function,
                            .name = "caller",
                            .qualified_name = "other.caller",
                            .file_id = fid_other,
                            .start_line = 10});

  const auto add_call = [&](NodeId dst, std::uint64_t line) {
    g.add_edge({.src = caller,
                .dst = dst,
                .kind = EdgeKind::Calls,
                .location = {.line = line, .column = 1}});
  };

  add_call(init_target, 11);
  add_call(mod_target, 12);
  add_call(mod_target, 13);
  add_call(deep_target, 14);
  add_call(other_target, 15);

  g.build_indexes();
  QueryEngine q(g);

  auto folder = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = "./pkg", .context = 10});
  REQUIRE(folder["results"]["nodes"].size() == 3);
  CHECK(folder["results"]["nodes"][0]["qualified_name"] ==
        "pkg.mod.mod_target");
  CHECK(folder["results"]["nodes"][0]["call_count"] == 2);
  CHECK(folder["results"]["nodes"][1]["qualified_name"] == "pkg.init_target");
  CHECK(folder["results"]["nodes"][2]["qualified_name"] ==
        "pkg.sub.deep.deep_target");

  auto nested = q.exec_query(QueryRequest{
      .op = "find_most_called", .symbol = "pkg/sub", .context = 10});
  REQUIRE(nested["results"]["nodes"].size() == 1);
  CHECK(nested["results"]["nodes"][0]["qualified_name"] ==
        "pkg.sub.deep.deep_target");

  auto module = q.exec_query(QueryRequest{
      .op = "find_most_called", .symbol = "pkg.mod", .context = 10});
  REQUIRE(module["results"]["nodes"].size() == 1);
  CHECK(module["results"]["nodes"][0]["qualified_name"] ==
        "pkg.mod.mod_target");

  auto exact_file = q.exec_query(QueryRequest{
      .op = "find_most_called", .symbol = "pkg/mod.py", .context = 10});
  REQUIRE(exact_file["results"]["nodes"].size() == 1);
  CHECK(exact_file["results"]["nodes"][0]["qualified_name"] ==
        "pkg.mod.mod_target");

  auto root = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = ".", .context = 10});
  REQUIRE(root["results"]["nodes"].size() == 4);
}

TEST_CASE("file_summary: lists imports and top-level symbols only") {
  Graph g;
  auto fid_a =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto fid_b =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});
  auto fid_c =
      g.add_file({.path = "c.py", .sha256 = "c", .language = Lang::Python});
  auto fid_empty =
      g.add_file({.path = "empty.py", .sha256 = "e", .language = Lang::Python});

  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = fid_a,
                            .start_line = 1,
                            .end_line = 80});
  auto file_b = g.add_node({.kind = NodeKind::File,
                            .name = "b.py",
                            .qualified_name = "b.py",
                            .file_id = fid_b,
                            .start_line = 1,
                            .end_line = 20});
  auto file_c = g.add_node({.kind = NodeKind::File,
                            .name = "c.py",
                            .qualified_name = "c.py",
                            .file_id = fid_c,
                            .start_line = 1,
                            .end_line = 30});
  g.add_node({.kind = NodeKind::File,
              .name = "empty.py",
              .qualified_name = "empty.py",
              .file_id = fid_empty,
              .start_line = 1,
              .end_line = 5});

  auto top_class =
      g.add_node({.kind = NodeKind::Class,
                  .name = "Parser",
                  .qualified_name = "a.Parser",
                  .file_id = fid_a,
                  .start_line = 5,
                  .end_line = 40,
                  .visibility = Visibility::Protected,
                  .modifiers = {.is_static = true, .is_abstract = true}});
  auto method = g.add_node({.kind = NodeKind::Method,
                            .name = "parse",
                            .qualified_name = "a.Parser.parse",
                            .file_id = fid_a,
                            .start_line = 10,
                            .end_line = 20});
  auto parameter = g.add_node({.kind = NodeKind::Parameter,
                               .name = "self",
                               .qualified_name = "a.Parser.parse.self",
                               .file_id = fid_a,
                               .start_line = 10,
                               .end_line = 10});
  auto local = g.add_node({.kind = NodeKind::Variable,
                           .name = "value",
                           .qualified_name = "a.Parser.parse.value",
                           .file_id = fid_a,
                           .start_line = 12,
                           .end_line = 12});
  auto nested_class = g.add_node({.kind = NodeKind::Class,
                                  .name = "Inner",
                                  .qualified_name = "a.Parser.Inner",
                                  .file_id = fid_a,
                                  .start_line = 25,
                                  .end_line = 35});
  auto top_func = g.add_node({.kind = NodeKind::Function,
                              .name = "main",
                              .qualified_name = "a.main",
                              .file_id = fid_a,
                              .start_line = 45,
                              .end_line = 60});
  auto top_var = g.add_node({.kind = NodeKind::Variable,
                             .name = "CONFIG",
                             .qualified_name = "a.CONFIG",
                             .file_id = fid_a,
                             .start_line = 65,
                             .end_line = 65});

  for (NodeId id :
       {top_class, method, parameter, local, nested_class, top_func, top_var}) {
    g.add_edge({.src = file_a, .dst = id, .kind = EdgeKind::Contains});
  }
  g.add_edge({.src = top_class, .dst = method, .kind = EdgeKind::Contains});
  g.add_edge(
      {.src = top_class, .dst = nested_class, .kind = EdgeKind::Contains});
  g.add_edge({.src = method, .dst = parameter, .kind = EdgeKind::Contains});
  g.add_edge({.src = method, .dst = local, .kind = EdgeKind::Contains});

  g.add_edge({.src = file_a,
              .dst = file_b,
              .kind = EdgeKind::Imports,
              .location = {.line = 2, .column = 1}});
  g.add_edge({.src = file_a,
              .dst = file_b,
              .kind = EdgeKind::Imports,
              .location = {.line = 3, .column = 1}});
  g.add_edge({.src = file_a,
              .dst = file_b,
              .kind = EdgeKind::Imports,
              .location = {.line = 3, .column = 8}});
  g.add_edge({.src = file_a,
              .dst = file_c,
              .kind = EdgeKind::Imports,
              .location = {.line = 4, .column = 1}});
  g.build_indexes();

  QueryEngine q(g);

  auto summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "a.py"});
  CHECK(summary["status"] == true);
  CHECK(summary["results"]["file"] == "a.py");
  CHECK(summary["results"]["name"] == "a.py");
  CHECK(summary["results"]["line_count"] == 80);
  REQUIRE(summary["results"]["imports"].size() == 2);
  CHECK(summary["results"]["imports"][0]["file"] == "b.py");
  CHECK(summary["results"]["imports"][0]["import_lines"] ==
        std::vector<int>{2, 3});
  CHECK(summary["results"]["imports"][1]["file"] == "c.py");
  CHECK(summary["results"]["imports"][1]["import_lines"] ==
        std::vector<int>{4});

  REQUIRE(summary["results"]["symbols"].size() == 3);
  const auto &symbols = summary["results"]["symbols"];
  CHECK(symbols[0]["name"] == "Parser");
  CHECK(symbols[0]["qualified_name"] == "a.Parser");
  CHECK(symbols[0]["kind"] == "class");
  CHECK(symbols[0]["start_line"] == 5);
  CHECK(symbols[0]["end_line"] == 40);
  CHECK(symbols[0]["visibility"] == "protected");
  CHECK(symbols[0]["modifiers"] ==
        std::vector<std::string>{"static", "abstract"});
  CHECK(symbols[1]["name"] == "main");
  CHECK(symbols[1]["kind"] == "function");
  CHECK(symbols[2]["name"] == "CONFIG");
  CHECK(symbols[2]["kind"] == "variable");

  auto normalized =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "./a.py"});
  CHECK(normalized["results"]["file"] == "a.py");

  auto module = q.exec_query(QueryRequest{.op = "file_summary", .symbol = "a"});
  CHECK(module["results"]["file"] == "a.py");

  auto empty =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "empty.py"});
  CHECK(empty["status"] == true);
  CHECK(empty["results"]["file"] == "empty.py");
  CHECK(empty["results"]["name"] == "empty.py");
  CHECK(empty["results"]["line_count"] == 5);
  CHECK(empty["results"]["imports"].empty());
  CHECK(empty["results"]["symbols"].empty());

  auto unknown =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "nope.py"});
  CHECK(unknown["status"] == true);
  CHECK(unknown["results"]["file"] == "");
  CHECK(unknown["results"]["name"] == "");
  CHECK(unknown["results"]["line_count"] == 0);
  CHECK(unknown["results"]["imports"].empty());
  CHECK(unknown["results"]["symbols"].empty());
}

TEST_CASE("queries: expose decorator metadata on node results") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = fid,
                            .start_line = 1,
                            .end_line = 100});

  auto base =
      g.add_node({.kind = NodeKind::Class,
                  .name = "Base",
                  .qualified_name = "a.Base",
                  .file_id = fid,
                  .start_line = 1,
                  .end_line = 10,
                  .decorators = {{.name = "base_dec", .args = "", .line = 1}}});
  auto base_method = g.add_node(
      {.kind = NodeKind::Method,
       .name = "m",
       .qualified_name = "a.Base.m",
       .file_id = fid,
       .start_line = 3,
       .end_line = 5,
       .visibility = Visibility::Protected,
       .decorators = {{.name = "abstractmethod", .args = "", .line = 2}}});
  auto child = g.add_node(
      {.kind = NodeKind::Class,
       .name = "Child",
       .qualified_name = "a.Child",
       .file_id = fid,
       .start_line = 20,
       .end_line = 35,
       .decorators = {{.name = "child_dec", .args = "", .line = 20}}});
  auto child_method = g.add_node(
      {.kind = NodeKind::Method,
       .name = "m",
       .qualified_name = "a.Child.m",
       .file_id = fid,
       .start_line = 22,
       .end_line = 24,
       .modifiers = {.is_override = true},
       .decorators = {{.name = "override", .args = "", .line = 21}}});
  auto target = g.add_node(
      {.kind = NodeKind::Function,
       .name = "target",
       .qualified_name = "a.target",
       .file_id = fid,
       .start_line = 40,
       .end_line = 42,
       .decorators = {
           {.name = "app.post", .args = "\"/target\"", .line = 40}}});
  auto caller = g.add_node(
      {.kind = NodeKind::Function,
       .name = "caller",
       .qualified_name = "a.caller",
       .file_id = fid,
       .start_line = 50,
       .end_line = 52,
       .decorators = {{.name = "app.get", .args = "\"/caller\"", .line = 50}}});
  auto parse_overload = g.add_node(
      {.kind = NodeKind::Function,
       .name = "parse",
       .qualified_name = "a.parse",
       .file_id = fid,
       .start_line = 60,
       .end_line = 60,
       .modifiers = {.is_overload = true},
       .decorators = {{.name = "typing.overload", .args = "", .line = 59}}});
  auto parse_impl =
      g.add_node({.kind = NodeKind::Function,
                  .name = "parse",
                  .qualified_name = "a.parse",
                  .file_id = fid,
                  .start_line = 64,
                  .end_line = 66,
                  .decorators = {{.name = "custom", .args = "", .line = 63}}});
  auto plain = g.add_node({.kind = NodeKind::Function,
                           .name = "plain",
                           .qualified_name = "a.plain",
                           .file_id = fid,
                           .start_line = 70,
                           .end_line = 72});

  for (NodeId id : {base, base_method, child, child_method, target, caller,
                    parse_overload, parse_impl, plain}) {
    g.add_edge({.src = file_a, .dst = id, .kind = EdgeKind::Contains});
  }
  g.add_edge({.src = base, .dst = base_method, .kind = EdgeKind::Contains});
  g.add_edge({.src = child, .dst = child_method, .kind = EdgeKind::Contains});
  g.add_edge({.src = child, .dst = base, .kind = EdgeKind::Inherits});
  g.add_edge({.src = caller,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 51, .column = 4}});
  g.build_indexes();

  QueryEngine q(g);

  auto check_decorator = [](const nlohmann::ordered_json &item,
                            const std::string &name, const std::string &args,
                            std::uint64_t line) {
    REQUIRE(item.contains("decorators"));
    REQUIRE(item["decorators"].is_array());
    REQUIRE(item["decorators"].size() == 1);
    CHECK(item["decorators"][0]["name"] == name);
    CHECK(item["decorators"][0]["args"] == args);
    CHECK(item["decorators"][0]["line"] == line);
  };

  auto find_node =
      [](const nlohmann::ordered_json &nodes,
         std::string_view qualified_name) -> const nlohmann::ordered_json * {
    for (const auto &node : nodes) {
      if (node["qualified_name"].get<std::string>() == qualified_name)
        return &node;
    }
    return nullptr;
  };

  auto def = q.exec_query(QueryRequest{.op = "find_def", .symbol = "a.target"});
  REQUIRE(def["results"].size() == 1);
  check_decorator(def["results"][0], "app.post", "\"/target\"", 40);

  auto plain_def =
      q.exec_query(QueryRequest{.op = "find_def", .symbol = "a.plain"});
  REQUIRE(plain_def["results"].size() == 1);
  CHECK(plain_def["results"][0]["decorators"].is_array());
  CHECK(plain_def["results"][0]["decorators"].empty());

  auto symbols =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^caller$"});
  REQUIRE(symbols["results"]["nodes"].size() == 1);
  check_decorator(symbols["results"]["nodes"][0], "app.get", "\"/caller\"", 50);

  auto enclosing = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "a.py:41"});
  REQUIRE(enclosing["results"]["nodes"].size() == 1);
  check_decorator(enclosing["results"]["nodes"][0], "app.post", "\"/target\"",
                  40);

  auto context =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "a.py"});
  const auto *context_target =
      find_node(context["results"]["nodes"], "a.target");
  REQUIRE(context_target != nullptr);
  check_decorator(*context_target, "app.post", "\"/target\"", 40);

  auto summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "a.py"});
  const auto *summary_target =
      find_node(summary["results"]["symbols"], "a.target");
  REQUIRE(summary_target != nullptr);
  check_decorator(*summary_target, "app.post", "\"/target\"", 40);

  auto most_called =
      q.exec_query(QueryRequest{.op = "find_most_called", .symbol = "*"});
  const auto *most_called_target =
      find_node(most_called["results"]["nodes"], "a.target");
  REQUIRE(most_called_target != nullptr);
  check_decorator(*most_called_target, "app.post", "\"/target\"", 40);

  auto callers =
      q.exec_query(QueryRequest{.op = "find_callers", .symbol = "a.target"});
  REQUIRE(callers["results"]["nodes"].size() == 1);
  check_decorator(callers["results"]["nodes"][0], "app.get", "\"/caller\"", 50);

  auto callees =
      q.exec_query(QueryRequest{.op = "find_callees", .symbol = "a.caller"});
  REQUIRE(callees["results"]["nodes"].size() == 1);
  check_decorator(callees["results"]["nodes"][0], "app.post", "\"/target\"",
                  40);

  auto graph =
      q.exec_query(QueryRequest{.op = "call_graph", .symbol = "a.caller"});
  const auto *graph_target = find_node(graph["results"]["nodes"], "a.target");
  REQUIRE(graph_target != nullptr);
  check_decorator(*graph_target, "app.post", "\"/target\"", 40);

  auto supers = q.exec_query(
      QueryRequest{.op = "find_superclasses", .symbol = "a.Child"});
  REQUIRE(supers["results"]["nodes"].size() == 1);
  check_decorator(supers["results"]["nodes"][0], "base_dec", "", 1);

  auto subs =
      q.exec_query(QueryRequest{.op = "find_subclasses", .symbol = "a.Base"});
  REQUIRE(subs["results"]["nodes"].size() == 1);
  check_decorator(subs["results"]["nodes"][0], "child_dec", "", 20);

  auto overrides =
      q.exec_query(QueryRequest{.op = "find_overrides", .symbol = "a.Child.m"});
  REQUIRE(overrides["results"]["nodes"].size() == 1);
  check_decorator(overrides["results"]["nodes"][0], "abstractmethod", "", 2);

  auto overloads =
      q.exec_query(QueryRequest{.op = "find_overloads", .symbol = "a.parse"});
  REQUIRE(overloads["results"]["nodes"].size() == 2);
  const nlohmann::ordered_json *overload_node = nullptr;
  const nlohmann::ordered_json *implementation_node = nullptr;
  for (const auto &node : overloads["results"]["nodes"]) {
    if (node["line"] == 60)
      overload_node = &node;
    if (node["line"] == 64)
      implementation_node = &node;
  }
  REQUIRE(overload_node != nullptr);
  REQUIRE(implementation_node != nullptr);
  check_decorator(*overload_node, "typing.overload", "", 59);
  check_decorator(*implementation_node, "custom", "", 63);

  auto symbol_context =
      q.exec_query(QueryRequest{.op = "symbol_context", .symbol = "a.target"});
  REQUIRE(symbol_context["results"]["definitions"].size() == 1);
  check_decorator(symbol_context["results"]["definitions"][0], "app.post",
                  "\"/target\"", 40);
  REQUIRE(symbol_context["results"]["callers"].size() == 1);
  check_decorator(symbol_context["results"]["callers"][0], "app.get",
                  "\"/caller\"", 50);
}

TEST_CASE("find_decorated: matches decorator names with regex") {
  Graph g;
  auto fid =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  g.add_node({.kind = NodeKind::File,
              .name = "a.py",
              .qualified_name = "a.py",
              .file_id = fid,
              .start_line = 1,
              .end_line = 50});

  g.add_node({.kind = NodeKind::Function,
              .name = "route_get",
              .qualified_name = "a.route_get",
              .file_id = fid,
              .start_line = 3,
              .visibility = Visibility::Public,
              .modifiers = {.is_async = true},
              .decorators = {{.name = "app.get", .args = "\"/\"", .line = 1}}});
  g.add_node(
      {.kind = NodeKind::Function,
       .name = "route_post",
       .qualified_name = "a.route_post",
       .file_id = fid,
       .start_line = 8,
       .decorators = {{.name = "app.post", .args = "\"/items\"", .line = 7}}});
  g.add_node({.kind = NodeKind::Class,
              .name = "Model",
              .qualified_name = "a.Model",
              .file_id = fid,
              .start_line = 15,
              .decorators = {
                  {.name = "dataclass", .args = "frozen=True", .line = 14}}});
  g.add_node(
      {.kind = NodeKind::Method,
       .name = "value",
       .qualified_name = "a.Model.value",
       .file_id = fid,
       .start_line = 20,
       .modifiers = {.is_static = true},
       .decorators = {{.name = "app.route", .args = "\"/value\"", .line = 18},
                      {.name = "staticmethod", .args = "", .line = 19}}});
  g.add_node({.kind = NodeKind::Function,
              .name = "plain",
              .qualified_name = "a.plain",
              .file_id = fid,
              .start_line = 30});
  g.build_indexes();

  QueryEngine q(g);

  auto routes = q.exec_query(
      QueryRequest{.op = "find_decorated", .symbol = "^app\\.(get|post)$"});
  CHECK(routes["status"] == true);
  REQUIRE(routes["results"]["nodes"].size() == 2);
  CHECK(routes["results"]["nodes"][0]["qualified_name"] == "a.route_get");
  CHECK(routes["results"]["nodes"][0]["file"] == "a.py");
  CHECK(routes["results"]["nodes"][0]["line"] == 3);
  CHECK(routes["results"]["nodes"][0]["visibility"] == "public");
  CHECK(routes["results"]["nodes"][0]["modifiers"][0] == "async");
  CHECK(routes["results"]["nodes"][0]["decorators"].size() == 1);
  CHECK(routes["results"]["nodes"][0]["decorators"][0]["name"] == "app.get");
  CHECK(routes["results"]["nodes"][0]["decorators"][0]["args"] == "\"/\"");
  CHECK(routes["results"]["nodes"][0]["decorators"][0]["line"] == 1);
  CHECK(routes["results"]["nodes"][1]["qualified_name"] == "a.route_post");

  auto utilities = q.exec_query(QueryRequest{
      .op = "find_decorated", .symbol = "^(dataclass|staticmethod)$"});
  REQUIRE(utilities["results"]["nodes"].size() == 2);
  CHECK(utilities["results"]["nodes"][0]["qualified_name"] == "a.Model");
  CHECK(utilities["results"]["nodes"][0]["decorators"][0]["args"] ==
        "frozen=True");
  CHECK(utilities["results"]["nodes"][1]["qualified_name"] == "a.Model.value");
  REQUIRE(utilities["results"]["nodes"][1]["decorators"].size() == 2);
  CHECK(utilities["results"]["nodes"][1]["decorators"][0]["name"] ==
        "app.route");
  CHECK(utilities["results"]["nodes"][1]["decorators"][1]["name"] ==
        "staticmethod");
  CHECK(utilities["results"]["nodes"][1]["modifiers"][0] == "static");

  auto app_decorated =
      q.exec_query(QueryRequest{.op = "find_decorated", .symbol = "^app\\."});
  REQUIRE(app_decorated["results"]["nodes"].size() == 3);

  auto no_match =
      q.exec_query(QueryRequest{.op = "find_decorated", .symbol = "^nope$"});
  CHECK(no_match["status"] == true);
  CHECK(no_match["results"]["nodes"].empty());

  auto invalid =
      q.exec_query(QueryRequest{.op = "find_decorated", .symbol = "["});
  CHECK(invalid["status"] == false);
  CHECK(invalid["error"].get<std::string>().starts_with("invalid regex: "));
}

TEST_CASE("find_dependents: reverse traverses dependency edges") {
  Graph g;
  auto fid_a =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto fid_b =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});
  auto fid_c =
      g.add_file({.path = "c.py", .sha256 = "c", .language = Lang::Python});
  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = fid_a,
                            .start_line = 1,
                            .end_line = 100});
  auto file_b = g.add_node({.kind = NodeKind::File,
                            .name = "b.py",
                            .qualified_name = "b.py",
                            .file_id = fid_b,
                            .start_line = 1,
                            .end_line = 100});
  auto file_c = g.add_node({.kind = NodeKind::File,
                            .name = "c.py",
                            .qualified_name = "c.py",
                            .file_id = fid_c,
                            .start_line = 1,
                            .end_line = 100});

  auto target = g.add_node(
      {.kind = NodeKind::Function,
       .name = "target",
       .qualified_name = "a.target",
       .file_id = fid_a,
       .start_line = 10,
       .end_line = 12,
       .visibility = Visibility::Public,
       .modifiers = {.is_async = true},
       .decorators = {{.name = "app.get", .args = "\"/\"", .line = 9}}});
  auto direct_caller = g.add_node({.kind = NodeKind::Function,
                                   .name = "direct_caller",
                                   .qualified_name = "a.direct_caller",
                                   .file_id = fid_a,
                                   .start_line = 20,
                                   .end_line = 22});
  auto referencer = g.add_node({.kind = NodeKind::Function,
                                .name = "referencer",
                                .qualified_name = "a.referencer",
                                .file_id = fid_a,
                                .start_line = 30,
                                .end_line = 32});
  auto second_hop = g.add_node({.kind = NodeKind::Function,
                                .name = "second_hop",
                                .qualified_name = "a.second_hop",
                                .file_id = fid_a,
                                .start_line = 40,
                                .end_line = 42});
  auto third_hop = g.add_node({.kind = NodeKind::Function,
                               .name = "third_hop",
                               .qualified_name = "a.third_hop",
                               .file_id = fid_a,
                               .start_line = 50,
                               .end_line = 52});
  auto base = g.add_node({.kind = NodeKind::Class,
                          .name = "Base",
                          .qualified_name = "a.Base",
                          .file_id = fid_a,
                          .start_line = 60,
                          .end_line = 62});
  auto child = g.add_node({.kind = NodeKind::Class,
                           .name = "Child",
                           .qualified_name = "a.Child",
                           .file_id = fid_a,
                           .start_line = 70,
                           .end_line = 72});

  for (NodeId id : {target, direct_caller, referencer, second_hop, third_hop,
                    base, child}) {
    g.add_edge({.src = file_a, .dst = id, .kind = EdgeKind::Contains});
  }

  g.add_edge({.src = direct_caller,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 21, .column = 1}});
  g.add_edge({.src = direct_caller,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 22, .column = 1}});
  g.add_edge({.src = referencer,
              .dst = target,
              .kind = EdgeKind::References,
              .location = {.line = 31, .column = 1}});
  g.add_edge({.src = second_hop,
              .dst = direct_caller,
              .kind = EdgeKind::Calls,
              .location = {.line = 41, .column = 1}});
  g.add_edge({.src = third_hop,
              .dst = second_hop,
              .kind = EdgeKind::References,
              .location = {.line = 51, .column = 1}});
  g.add_edge({.src = target,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 11, .column = 1}});
  g.add_edge({.src = child,
              .dst = base,
              .kind = EdgeKind::Inherits,
              .location = {.line = 70, .column = 1}});
  g.add_edge({.src = file_b,
              .dst = file_a,
              .kind = EdgeKind::Imports,
              .location = {.line = 1, .column = 1}});
  g.add_edge({.src = file_c,
              .dst = file_b,
              .kind = EdgeKind::Imports,
              .location = {.line = 1, .column = 1}});
  g.build_indexes();

  QueryEngine q(g);

  auto find_node =
      [](const nlohmann::ordered_json &nodes,
         std::string_view qualified_name) -> const nlohmann::ordered_json * {
    for (const auto &node : nodes) {
      if (node["qualified_name"].get<std::string>() == qualified_name)
        return &node;
    }
    return nullptr;
  };

  auto two_hops = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "a.target", .context = 2});
  CHECK(two_hops["status"] == true);
  REQUIRE(two_hops["results"]["nodes"].size() == 4);
  const auto *target_node = find_node(two_hops["results"]["nodes"], "a.target");
  const auto *caller_node =
      find_node(two_hops["results"]["nodes"], "a.direct_caller");
  const auto *ref_node =
      find_node(two_hops["results"]["nodes"], "a.referencer");
  const auto *second_node =
      find_node(two_hops["results"]["nodes"], "a.second_hop");
  REQUIRE(target_node != nullptr);
  REQUIRE(caller_node != nullptr);
  REQUIRE(ref_node != nullptr);
  REQUIRE(second_node != nullptr);
  CHECK((*target_node)["depth"] == 0);
  CHECK((*target_node)["kind"] == "function");
  CHECK((*target_node)["visibility"] == "public");
  CHECK((*target_node)["modifiers"][0] == "async");
  CHECK((*target_node)["decorators"][0]["name"] == "app.get");
  CHECK((*caller_node)["depth"] == 1);
  CHECK((*ref_node)["depth"] == 1);
  CHECK((*second_node)["depth"] == 2);
  CHECK(find_node(two_hops["results"]["nodes"], "a.third_hop") == nullptr);
  CHECK(find_node(two_hops["results"]["nodes"], "a.py") == nullptr);

  const auto &edges = two_hops["results"]["edges"];
  REQUIRE(edges.size() == 4);
  int caller_edges = 0;
  bool found_reference = false;
  bool found_second_hop = false;
  for (const auto &edge : edges) {
    const std::string kind = edge["kind"];
    CHECK(kind != "contains");

    if (edge["src"] == (*caller_node)["id"] &&
        edge["dst"] == (*target_node)["id"] && kind == "calls") {
      ++caller_edges;
    }
    if (edge["src"] == (*ref_node)["id"] &&
        edge["dst"] == (*target_node)["id"] && kind == "references" &&
        edge["line"] == 31) {
      found_reference = true;
    }
    if (edge["src"] == (*second_node)["id"] &&
        edge["dst"] == (*caller_node)["id"] && kind == "calls" &&
        edge["line"] == 41) {
      found_second_hop = true;
    }
  }
  CHECK(caller_edges == 2);
  CHECK(found_reference);
  CHECK(found_second_hop);

  auto three_hops = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "a.target", .context = 3});
  REQUIRE(three_hops["results"]["nodes"].size() == 5);
  const auto *third_node =
      find_node(three_hops["results"]["nodes"], "a.third_hop");
  REQUIRE(third_node != nullptr);
  CHECK((*third_node)["depth"] == 3);

  auto default_depth =
      q.exec_query(QueryRequest{.op = "find_dependents", .symbol = "a.target"});
  REQUIRE(default_depth["results"]["nodes"].size() == 5);

  auto one_hop = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "a.target", .context = 1});
  REQUIRE(one_hop["results"]["nodes"].size() == 3);
  CHECK(find_node(one_hop["results"]["nodes"], "a.second_hop") == nullptr);

  auto negatives = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "a.target", .context = -1});
  CHECK(negatives["status"] == false);
  CHECK(negatives["error"] == "context must be non-negative");

  auto file_deps = q.exec_query(
      QueryRequest{.op = "find_dependents", .symbol = "a.py", .context = 2});
  REQUIRE(file_deps["results"]["nodes"].size() == 3);
  const auto *file_a_node = find_node(file_deps["results"]["nodes"], "a.py");
  const auto *file_b_node = find_node(file_deps["results"]["nodes"], "b.py");
  const auto *file_c_node = find_node(file_deps["results"]["nodes"], "c.py");
  REQUIRE(file_a_node != nullptr);
  REQUIRE(file_b_node != nullptr);
  REQUIRE(file_c_node != nullptr);
  CHECK((*file_a_node)["depth"] == 0);
  CHECK((*file_b_node)["depth"] == 1);
  CHECK((*file_c_node)["depth"] == 2);
  REQUIRE(file_deps["results"]["edges"].size() == 2);
  bool found_b_imports_a = false;
  bool found_c_imports_b = false;
  for (const auto &edge : file_deps["results"]["edges"]) {
    if (edge["src"] == (*file_b_node)["id"] &&
        edge["dst"] == (*file_a_node)["id"] && edge["kind"] == "imports")
      found_b_imports_a = true;
    if (edge["src"] == (*file_c_node)["id"] &&
        edge["dst"] == (*file_b_node)["id"] && edge["kind"] == "imports")
      found_c_imports_b = true;
  }
  CHECK(found_b_imports_a);
  CHECK(found_c_imports_b);

  auto base_deps = q.exec_query(
      QueryRequest{.op = "find_dependents", .symbol = "a.Base", .context = 1});
  REQUIRE(base_deps["results"]["nodes"].size() == 2);
  REQUIRE(base_deps["results"]["edges"].size() == 1);
  CHECK(base_deps["results"]["edges"][0]["kind"] == "inherits");

  auto unknown = q.exec_query(
      QueryRequest{.op = "find_dependents", .symbol = "nope", .context = 2});
  CHECK(unknown["status"] == true);
  CHECK(unknown["results"]["nodes"].empty());
  CHECK(unknown["results"]["edges"].empty());
}

TEST_CASE("queries: src layout fallback and standard node fields") {
  Graph g;
  auto fid = g.add_file(
      {.path = "src/pkg/mod.py", .sha256 = "x", .language = Lang::Python});
  auto file = g.add_node({.kind = NodeKind::File,
                          .name = "mod.py",
                          .qualified_name = "src/pkg/mod.py",
                          .file_id = fid,
                          .start_line = 1,
                          .end_line = 20});
  auto func = g.add_node({.kind = NodeKind::Function,
                          .name = "func",
                          .qualified_name = "src.pkg.mod.func",
                          .file_id = fid,
                          .start_line = 2,
                          .end_line = 5});
  auto caller = g.add_node({.kind = NodeKind::Function,
                            .name = "caller",
                            .qualified_name = "src.pkg.mod.caller",
                            .file_id = fid,
                            .start_line = 8,
                            .end_line = 10});
  g.add_edge({.src = file, .dst = func, .kind = EdgeKind::Contains});
  g.add_edge({.src = file, .dst = caller, .kind = EdgeKind::Contains});
  g.add_edge({.src = caller,
              .dst = func,
              .kind = EdgeKind::Calls,
              .location = {.line = 9, .column = 4}});
  g.build_indexes();

  QueryEngine q(g);

  auto def =
      q.exec_query(QueryRequest{.op = "find_def", .symbol = "pkg.mod.func"});
  REQUIRE(def["results"].size() == 1);
  CHECK(def["results"][0]["qualified_name"] == "src.pkg.mod.func");
  CHECK(def["results"][0]["name"] == "func");
  CHECK(def["results"][0]["line"] == 2);
  CHECK(def["results"][0]["start_line"] == 2);
  CHECK(def["results"][0]["end_line"] == 5);

  auto symbols =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^func$"});
  REQUIRE(symbols["results"]["nodes"].size() == 1);
  CHECK(symbols["results"]["nodes"][0]["line"] == 2);
  CHECK(symbols["results"]["nodes"][0]["end_line"] == 5);

  auto context =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "pkg/mod.py"});
  REQUIRE(context["results"]["nodes"].size() == 2);
  CHECK(context["results"]["nodes"][0]["file"] == "src/pkg/mod.py");
  CHECK(context["results"]["nodes"][0]["line"] == 2);
  CHECK(context["results"]["nodes"][0]["start_line"] == 2);
  CHECK(context["results"]["nodes"][0]["end_line"] == 5);

  auto summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "pkg.mod"});
  CHECK(summary["results"]["file"] == "src/pkg/mod.py");
  REQUIRE(summary["results"]["symbols"].size() == 2);
  CHECK(summary["results"]["symbols"][0]["file"] == "src/pkg/mod.py");
  CHECK(summary["results"]["symbols"][0]["line"] == 2);
  CHECK(summary["results"]["symbols"][0]["start_line"] == 2);
  CHECK(summary["results"]["symbols"][0]["end_line"] == 5);

  auto enclosing = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "pkg/mod.py:3"});
  REQUIRE(enclosing["results"]["nodes"].size() == 1);
  CHECK(enclosing["results"]["nodes"][0]["file"] == "src/pkg/mod.py");
  CHECK(enclosing["results"]["nodes"][0]["line"] == 2);
  CHECK(enclosing["results"]["nodes"][0]["start_line"] == 2);
  CHECK(enclosing["results"]["nodes"][0]["end_line"] == 5);

  auto callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "pkg.mod.func"});
  REQUIRE(callers["results"]["nodes"].size() == 1);
  CHECK(callers["results"]["nodes"][0]["line"] == 8);
  CHECK(callers["results"]["nodes"][0]["end_line"] == 10);

  auto callees = q.exec_query(
      QueryRequest{.op = "find_callees", .symbol = "pkg.mod.caller"});
  REQUIRE(callees["results"]["nodes"].size() == 1);
  CHECK(callees["results"]["nodes"][0]["line"] == 2);
  CHECK(callees["results"]["nodes"][0]["end_line"] == 5);

  auto graph = q.exec_query(
      QueryRequest{.op = "call_graph", .symbol = "pkg.mod.caller"});
  const auto &graph_nodes = graph["results"]["nodes"];
  auto target = std::find_if(
      graph_nodes.begin(), graph_nodes.end(), [](const auto &node) {
        return node["qualified_name"] == "src.pkg.mod.func";
      });
  REQUIRE(target != graph_nodes.end());
  CHECK((*target)["end_line"] == 5);

  auto dependents = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "pkg.mod.func", .context = 1});
  const auto &dep_nodes = dependents["results"]["nodes"];
  auto dependent =
      std::find_if(dep_nodes.begin(), dep_nodes.end(), [](const auto &node) {
        return node["qualified_name"] == "src.pkg.mod.caller";
      });
  REQUIRE(dependent != dep_nodes.end());
  CHECK((*dependent)["line"] == 8);
  CHECK((*dependent)["end_line"] == 10);
}

TEST_CASE("impact_analysis: summarizes direct and transitive dependents") {
  Graph g;
  auto fid_a =
      g.add_file({.path = "a.py", .sha256 = "a", .language = Lang::Python});
  auto fid_b =
      g.add_file({.path = "b.py", .sha256 = "b", .language = Lang::Python});
  auto fid_c =
      g.add_file({.path = "c.py", .sha256 = "c", .language = Lang::Python});

  auto file_a = g.add_node({.kind = NodeKind::File,
                            .name = "a.py",
                            .qualified_name = "a.py",
                            .file_id = fid_a,
                            .start_line = 1,
                            .end_line = 30});
  auto file_b = g.add_node({.kind = NodeKind::File,
                            .name = "b.py",
                            .qualified_name = "b.py",
                            .file_id = fid_b,
                            .start_line = 1,
                            .end_line = 30});
  auto file_c = g.add_node({.kind = NodeKind::File,
                            .name = "c.py",
                            .qualified_name = "c.py",
                            .file_id = fid_c,
                            .start_line = 1,
                            .end_line = 30});

  auto target = g.add_node({.kind = NodeKind::Function,
                            .name = "target",
                            .qualified_name = "a.target",
                            .file_id = fid_a,
                            .start_line = 10,
                            .end_line = 12});
  auto caller = g.add_node({.kind = NodeKind::Function,
                            .name = "call1",
                            .qualified_name = "b.call1",
                            .file_id = fid_b,
                            .start_line = 5,
                            .end_line = 8});
  auto referencer = g.add_node({.kind = NodeKind::Function,
                                .name = "ref1",
                                .qualified_name = "b.ref1",
                                .file_id = fid_b,
                                .start_line = 12,
                                .end_line = 15});
  auto transitive = g.add_node({.kind = NodeKind::Function,
                                .name = "trans1",
                                .qualified_name = "c.trans1",
                                .file_id = fid_c,
                                .start_line = 4,
                                .end_line = 6});

  for (auto [src, dst] :
       std::vector<std::pair<NodeId, NodeId>>{{file_a, target},
                                              {file_b, caller},
                                              {file_b, referencer},
                                              {file_c, transitive}}) {
    g.add_edge({.src = src, .dst = dst, .kind = EdgeKind::Contains});
  }

  g.add_edge({.src = caller,
              .dst = target,
              .kind = EdgeKind::Calls,
              .location = {.line = 6, .column = 1}});
  g.add_edge({.src = referencer,
              .dst = target,
              .kind = EdgeKind::References,
              .location = {.line = 13, .column = 2}});
  g.add_edge({.src = transitive,
              .dst = caller,
              .kind = EdgeKind::Calls,
              .location = {.line = 5, .column = 1}});
  g.add_edge({.src = file_b,
              .dst = file_a,
              .kind = EdgeKind::Imports,
              .location = {.line = 1, .column = 1}});
  g.add_edge({.src = file_c,
              .dst = file_b,
              .kind = EdgeKind::Imports,
              .location = {.line = 1, .column = 1}});
  g.build_indexes();

  QueryEngine q(g);

  auto report = q.exec_query(QueryRequest{
      .op = "impact_analysis", .symbol = "a.target", .context = 2});
  CHECK(report["status"] == true);
  CHECK(report["op"] == "impact_analysis");
  const auto &results = report["results"];
  CHECK(results["symbol"] == "a.target");
  CHECK(results["depth"] == 2);

  REQUIRE(results["targets"].size() == 1);
  CHECK(results["targets"][0]["file"] == "a.py");
  CHECK(results["targets"][0]["line"] == 10);
  CHECK(results["targets"][0]["end_line"] == 12);
  CHECK(results["targets"][0]["name"] == "target");
  CHECK(results["targets"][0]["qualified_name"] == "a.target");
  CHECK(results["targets"][0]["kind"] == "function");
  CHECK_FALSE(results["targets"][0].contains("depth"));

  REQUIRE(results["direct_dependents"].size() == 2);
  const auto &direct = results["direct_dependents"];
  CHECK(direct[0]["qualified_name"] == "b.call1");
  CHECK(direct[0]["depth"] == 1);
  REQUIRE(direct[0]["relations"].size() == 1);
  CHECK(direct[0]["relations"][0]["kind"] == "calls");
  CHECK(direct[0]["relations"][0]["line"] == 6);
  CHECK(direct[0]["relations"][0]["column"] == 1);
  CHECK(direct[0]["relations"][0]["to"] == "a.target");
  CHECK(direct[1]["qualified_name"] == "b.ref1");
  CHECK(direct[1]["relations"][0]["kind"] == "references");
  CHECK(direct[1]["relations"][0]["line"] == 13);
  CHECK(direct[1]["relations"][0]["to"] == "a.target");

  REQUIRE(results["transitive_dependents"].size() == 1);
  const auto &trans = results["transitive_dependents"][0];
  CHECK(trans["qualified_name"] == "c.trans1");
  CHECK(trans["depth"] == 2);
  REQUIRE(trans["relations"].size() == 1);
  CHECK(trans["relations"][0]["kind"] == "calls");
  CHECK(trans["relations"][0]["line"] == 5);
  CHECK(trans["relations"][0]["to"] == "b.call1");

  REQUIRE(results["affected_files"].size() == 2);
  CHECK(results["affected_files"][0]["file"] == "b.py");
  CHECK(results["affected_files"][0]["count"] == 2);
  CHECK(results["affected_files"][0]["max_depth"] == 1);
  CHECK(results["affected_files"][0]["kinds"] ==
        std::vector<std::string>{"calls", "references"});
  CHECK(results["affected_files"][1]["file"] == "c.py");
  CHECK(results["affected_files"][1]["count"] == 1);
  CHECK(results["affected_files"][1]["max_depth"] == 2);
  CHECK(results["affected_files"][1]["kinds"] ==
        std::vector<std::string>{"calls"});

  CHECK(results["summary"]["direct_count"] == 2);
  CHECK(results["summary"]["transitive_count"] == 1);
  CHECK(results["summary"]["file_count"] == 2);
  CHECK(results["summary"]["module_importer_count"] == 2);
  CHECK(results["summary"]["edge_kinds"]["calls"] == 2);
  CHECK(results["summary"]["edge_kinds"]["references"] == 1);

  REQUIRE(results["module_importers"].size() == 2);
  CHECK(results["module_importers"][0]["file"] == "b.py");
  CHECK(results["module_importers"][0]["depth"] == 1);
  CHECK(results["module_importers"][1]["file"] == "c.py");
  CHECK(results["module_importers"][1]["depth"] == 2);

  auto shallow = q.exec_query(QueryRequest{
      .op = "impact_analysis", .symbol = "a.target", .context = 1});
  REQUIRE(shallow["results"]["direct_dependents"].size() == 2);
  CHECK(shallow["results"]["transitive_dependents"].empty());
  CHECK(shallow["results"]["affected_files"].size() == 1);
  CHECK(shallow["results"]["summary"]["edge_kinds"]["calls"] == 1);
  REQUIRE(shallow["results"]["module_importers"].size() == 1);
  CHECK(shallow["results"]["module_importers"][0]["file"] == "b.py");
  CHECK(shallow["results"]["module_importers"][0]["depth"] == 1);
  CHECK(shallow["results"]["summary"]["module_importer_count"] == 1);

  auto file_report = q.exec_query(
      QueryRequest{.op = "impact_analysis", .symbol = "a.py", .context = 2});
  REQUIRE(file_report["results"]["targets"].size() == 1);
  CHECK(file_report["results"]["targets"][0]["kind"] == "file");
  REQUIRE(file_report["results"]["direct_dependents"].size() == 1);
  CHECK(file_report["results"]["direct_dependents"][0]["qualified_name"] ==
        "b.py");
  REQUIRE(file_report["results"]["transitive_dependents"].size() == 1);
  CHECK(file_report["results"]["transitive_dependents"][0]["qualified_name"] ==
        "c.py");
  REQUIRE(file_report["results"]["module_importers"].size() == 2);
  CHECK(file_report["results"]["module_importers"][0]["file"] == "b.py");
  CHECK(file_report["results"]["module_importers"][1]["file"] == "c.py");

  auto unknown =
      q.exec_query(QueryRequest{.op = "impact_analysis", .symbol = "missing"});
  CHECK(unknown["status"] == true);
  CHECK(unknown["results"]["depth"] == 3);
  CHECK(unknown["results"]["targets"].empty());
  CHECK(unknown["results"]["direct_dependents"].empty());
  CHECK(unknown["results"]["transitive_dependents"].empty());
  CHECK(unknown["results"]["affected_files"].empty());
  CHECK(unknown["results"]["module_importers"].empty());
  CHECK(unknown["results"]["summary"]["direct_count"] == 0);
  CHECK(unknown["results"]["summary"]["transitive_count"] == 0);
  CHECK(unknown["results"]["summary"]["file_count"] == 0);
  CHECK(unknown["results"]["summary"]["module_importer_count"] == 0);
  CHECK(unknown["results"]["summary"]["edge_kinds"].empty());

  auto negative = q.exec_query(QueryRequest{
      .op = "impact_analysis", .symbol = "a.target", .context = -1});
  CHECK(negative["status"] == false);
  CHECK(negative["op"] == "impact_analysis");
  CHECK(negative["error"] == "context must be non-negative");
}
