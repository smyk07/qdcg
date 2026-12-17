#include "core/errors.hpp"
#include "core/snapshot.hpp"
#include "qdcg.pb.h"

#include <doctest/doctest.h>

#include <fstream>

using namespace qdcg::core;

TEST_CASE("SnapshotStore: round-trip preserves graph") {
  Graph g;
  const NodeId a =
      g.add_node({.kind = NodeKind::Function,
                  .name = "foo",
                  .qualified_name = "m.foo",
                  .file_id = 0,
                  .start_line = 10,
                  .end_line = 20,
                  .visibility = Visibility::Protected,
                  .modifiers =
                      {
                          .is_static = true,
                          .is_async = true,
                          .is_abstract = true,
                          .is_override = true,
                          .is_overload = true,
                      },
                  .decorators = {
                      {.name = "app.get", .args = "\"/\"", .line = 9},
                      {.name = "staticmethod", .args = "", .line = 8},
                  }});
  const NodeId b = g.add_node(
      {.kind = NodeKind::Function, .name = "bar", .qualified_name = "m.bar"});
  g.add_file(
      {.path = "src/m.py", .sha256 = "deadbeef", .language = Lang::Python});
  g.add_edge({.src = a,
              .dst = b,
              .kind = EdgeKind::Calls,
              .location = {.line = 12, .column = 4},
              .default_snippet = "foo()\n"});
  g.build_indexes();

  auto tmp = std::filesystem::temp_directory_path() / "qdcg-test.qdcg";
  snapshot_save(g, tmp);
  Graph loaded = snapshot_load(tmp);
  std::filesystem::remove(tmp);

  CHECK(loaded.node_count() == g.node_count());
  CHECK(loaded.edge_count() == g.edge_count());
  CHECK(loaded.file_count() == g.file_count());
  CHECK(loaded.nodes[a].start_line == 10);
  CHECK(loaded.nodes[a].end_line == 20);
  CHECK(loaded.nodes[a].visibility == Visibility::Protected);
  CHECK(loaded.nodes[a].modifiers.is_static);
  CHECK(loaded.nodes[a].modifiers.is_async);
  CHECK(loaded.nodes[a].modifiers.is_abstract);
  CHECK(loaded.nodes[a].modifiers.is_override);
  CHECK(loaded.nodes[a].modifiers.is_overload);
  REQUIRE(loaded.nodes[a].decorators.size() == 2);
  CHECK(loaded.nodes[a].decorators[0].name == "app.get");
  CHECK(loaded.nodes[a].decorators[0].args == "\"/\"");
  CHECK(loaded.nodes[a].decorators[0].line == 9);
  CHECK(loaded.nodes[a].decorators[1].name == "staticmethod");
  CHECK(loaded.nodes[a].decorators[1].args.empty());
  CHECK(loaded.nodes[a].decorators[1].line == 8);
  CHECK(loaded.files[0].language == Lang::Python);
  CHECK(loaded.find_exact("m.foo").size() == 1);
  CHECK(loaded.out_edges(a).size() == 1);
  CHECK(loaded.edges[0].location.line == 12);
  CHECK(loaded.edges[0].location.column == 4);
  CHECK(loaded.edges[0].default_snippet == "foo()\n");
}

TEST_CASE("SnapshotStore: schema_mismatch carries versions") {
  qdcg::proto::Graph pb;
  pb.set_format_version(999);

  auto tmp = std::filesystem::temp_directory_path() / "qdcg-badschema.qdcg";
  {
    std::ofstream out(tmp, std::ios::binary);
    REQUIRE(pb.SerializeToOstream(&out));
    out.flush();
  }

  try {
    snapshot_load(tmp);
    FAIL("expected schema_mismatch");
  }

  catch (const qdcg::core::errors::schema_mismatch &e) {
    CHECK(e.found() == 999);
    CHECK(e.expected() == kFormatVersion);
  }

  std::filesystem::remove(tmp);
}

TEST_CASE("SnapshotStore: corrupt file throws snapshot_corrupt") {
  auto tmp = std::filesystem::temp_directory_path() / "qdcg-garbage.qdcg";
  {
    std::ofstream out(tmp, std::ios::binary);
    out.write("not a protobuf", 14);
  }

  CHECK_THROWS_AS(snapshot_load(tmp), qdcg::core::errors::snapshot_corrupt);

  std::filesystem::remove(tmp);
}

TEST_CASE("SnapshotStore: empty file throws snapshot_corrupt") {
  auto tmp = std::filesystem::temp_directory_path() / "qdcg-empty.qdcg";
  {
    std::ofstream out(tmp, std::ios::binary);
  }

  CHECK_THROWS_AS(snapshot_load(tmp), qdcg::core::errors::snapshot_corrupt);

  std::filesystem::remove(tmp);
}

TEST_CASE("SnapshotStore: missing file throws snapshot_corrupt") {
  auto tmp = std::filesystem::temp_directory_path() / "qdcg-nonexistent.qdcg";
  std::filesystem::remove(tmp);

  CHECK_THROWS_AS(snapshot_load(tmp), qdcg::core::errors::snapshot_corrupt);
}
