#include "core/errors.hpp"
#include "core/graph.hpp"
#include "core/indexer.hpp"
#include "core/lang/ts/pythontsextractor.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <set>
#include <string_view>
#include <vector>

using namespace qdcg::core;

namespace {

NodeId add_syn_to_graph(Graph &graph, const std::filesystem::path &repo,
                        const std::filesystem::path &file,
                        const lang::ts::SynResult &syn,
                        std::vector<NodeId> &local_to_global) {
  const auto relative = std::filesystem::relative(file, repo).generic_string();

  const FileId file_id = graph.add_file(
      {.path = relative, .sha256 = "", .language = Lang::Python});

  const NodeId file_node = graph.add_node({.kind = NodeKind::File,
                                           .name = file.filename().string(),
                                           .qualified_name = relative,
                                           .file_id = file_id,
                                           .start_line = 1,
                                           .end_line = 1});

  local_to_global.clear();
  local_to_global.reserve(syn.nodes.size());

  for (const Node &node : syn.nodes) {
    Node copy = node;
    copy.file_id = file_id;
    local_to_global.push_back(graph.add_node(std::move(copy)));
  }

  for (const lang::ts::LocalEdge &edge : syn.local_edges) {
    graph.add_edge({.src = local_to_global[edge.src_local],
                    .dst = local_to_global[edge.dst_local],
                    .kind = edge.kind});
  }

  return file_node;
}

} // namespace

TEST_CASE("PythonTSExtractor: hello world") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-main";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "def main():\n"
         "    print(\"Hello, World\")\n"
         "\n"
         "\n"
         "if __name__ == \"__main__\":\n"
         "    main()\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  REQUIRE(res.nodes.size() == 1);
  CHECK(res.nodes[0].name == "main");
  CHECK(res.nodes[0].kind == NodeKind::Function);
  CHECK(res.nodes[0].qualified_name == "test.main");
  CHECK(res.nodes[0].start_line == 1);
  CHECK(res.nodes[0].end_line == 2);
}

TEST_CASE("PythonTSExtractor: class with method vs function") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-main";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "class Greeter:\n"
         "    def greet(self, name):\n"
         "        return f\"Hello, {name}\"\n"
         "def greet(name):\n"
         "    return f\"Hello, {name}, from another function!\"\n";
  }

  lang::ts::PythonTSExtractor ex(repo);

  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  REQUIRE(res.nodes.size() == 6);

  CHECK(res.nodes[0].kind == NodeKind::Class);
  CHECK(res.nodes[0].qualified_name == "test.Greeter");

  CHECK(res.nodes[1].kind == NodeKind::Method);
  CHECK(res.nodes[1].qualified_name == "test.Greeter.greet");
  CHECK(res.nodes[1].start_line == 2);
  CHECK(res.nodes[1].end_line == 3);

  CHECK(res.nodes[2].kind == NodeKind::Parameter);
  CHECK(res.nodes[2].qualified_name == "test.Greeter.greet.self");

  CHECK(res.nodes[3].kind == NodeKind::Parameter);
  CHECK(res.nodes[3].qualified_name == "test.Greeter.greet.name");

  CHECK(res.nodes[4].kind == NodeKind::Function);
  CHECK(res.nodes[4].qualified_name == "test.greet");
  CHECK(res.nodes[4].start_line == 4);
  CHECK(res.nodes[4].end_line == 5);

  CHECK(res.nodes[5].kind == NodeKind::Parameter);
  CHECK(res.nodes[5].qualified_name == "test.greet.name");
}

TEST_CASE("PythonTSExtractor: function-local variables vs global variables") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-main";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "x = 67\n"
         "def f():\n"
         "    x = 1\n"
         "    return x\n";
  }

  lang::ts::PythonTSExtractor ex(repo);

  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  CHECK(res.nodes.size() == 3);
  CHECK(res.nodes[0].kind == NodeKind::Variable);
  CHECK(res.nodes[0].qualified_name == "test.x");
  CHECK(res.nodes[1].kind == NodeKind::Function);
  CHECK(res.nodes[2].kind == NodeKind::Variable);
  CHECK(res.nodes[2].qualified_name == "test.f.x");
}

TEST_CASE("PythonTSExtractor: syntax error throws extraction_error") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-syntax";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "broken.py";

  {
    std::ofstream f(file);
    f << "def broken(:\n"
         "    pass\n";
  }

  lang::ts::PythonTSExtractor ex(repo);

  CHECK_THROWS_AS(ex.extract_syn(file), errors::extraction_error);

  std::filesystem::remove_all(repo);
}

TEST_CASE("PythonTSExtractor: missing file throws extraction_error") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-missing";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  lang::ts::PythonTSExtractor ex(repo);

  CHECK_THROWS_AS(ex.extract_syn(repo / "missing.py"),
                  errors::extraction_error);

  std::filesystem::remove_all(repo);
}

TEST_CASE("PythonTSExtractor: function parameters") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-params";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "def f(a, b: int = 1, *args, c=2, **kwargs):\n"
         "    pass\n"
         "class C:\n"
         "    def m(self, x):\n"
         "        pass\n"
         "def g(a: int, *args: str, **kwargs: int):\n"
         "    pass\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  REQUIRE(res.nodes.size() == 14);

  CHECK(res.nodes[0].kind == NodeKind::Function);
  CHECK(res.nodes[0].qualified_name == "test.f");

  CHECK(res.nodes[1].kind == NodeKind::Parameter);
  CHECK(res.nodes[1].qualified_name == "test.f.a");

  CHECK(res.nodes[2].kind == NodeKind::Parameter);
  CHECK(res.nodes[2].qualified_name == "test.f.b");

  CHECK(res.nodes[3].kind == NodeKind::Parameter);
  CHECK(res.nodes[3].qualified_name == "test.f.args");

  CHECK(res.nodes[4].kind == NodeKind::Parameter);
  CHECK(res.nodes[4].qualified_name == "test.f.c");

  CHECK(res.nodes[5].kind == NodeKind::Parameter);
  CHECK(res.nodes[5].qualified_name == "test.f.kwargs");

  CHECK(res.nodes[6].kind == NodeKind::Class);
  CHECK(res.nodes[6].qualified_name == "test.C");

  CHECK(res.nodes[7].kind == NodeKind::Method);
  CHECK(res.nodes[7].qualified_name == "test.C.m");

  CHECK(res.nodes[8].kind == NodeKind::Parameter);
  CHECK(res.nodes[8].qualified_name == "test.C.m.self");

  CHECK(res.nodes[9].kind == NodeKind::Parameter);
  CHECK(res.nodes[9].qualified_name == "test.C.m.x");

  CHECK(res.nodes[10].kind == NodeKind::Function);
  CHECK(res.nodes[10].qualified_name == "test.g");

  CHECK(res.nodes[11].kind == NodeKind::Parameter);
  CHECK(res.nodes[11].qualified_name == "test.g.a");

  CHECK(res.nodes[12].kind == NodeKind::Parameter);
  CHECK(res.nodes[12].qualified_name == "test.g.args");

  CHECK(res.nodes[13].kind == NodeKind::Parameter);
  CHECK(res.nodes[13].qualified_name == "test.g.kwargs");
}

TEST_CASE("PythonTSExtractor: module and class binding forms") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-bindings";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "class C:\n"
         "    class_var = 1\n"
         "    class_var += 2\n"
         "    for item in []:\n"
         "        pass\n"
         "    with open(\"x\") as fh:\n"
         "        pass\n"
         "    try:\n"
         "        pass\n"
         "    except Exception as exc:\n"
         "        pass\n"
         "    if (walrus := 1):\n"
         "        pass\n"
         "    type Alias = int\n"
         "aug = 1\n"
         "aug += 2\n"
         "for i, j in []:\n"
         "    pass\n"
         "with open(\"x\") as fh, open(\"y\") as (g, h):\n"
         "    pass\n"
         "try:\n"
         "    pass\n"
         "except Exception as e:\n"
         "    pass\n"
         "if (w := 1):\n"
         "    pass\n"
         "type ModAlias = list[int]\n"
         "def f():\n"
         "    local = 1\n"
         "    local += 2\n"
         "    for x in []:\n"
         "        pass\n"
         "    with open(\"x\") as y:\n"
         "        pass\n"
         "    try:\n"
         "        pass\n"
         "    except Exception as z:\n"
         "        pass\n"
         "    if (q := 1):\n"
         "        pass\n"
         "    type L = int\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  std::set<std::string> names;
  for (const auto &n : res.nodes)
    names.insert(n.qualified_name);

  CHECK(names.contains("test.C.class_var"));
  CHECK(names.contains("test.C.item"));
  CHECK(names.contains("test.C.fh"));
  CHECK(names.contains("test.C.exc"));
  CHECK(names.contains("test.C.walrus"));
  CHECK(names.contains("test.C.Alias"));

  CHECK(names.contains("test.aug"));
  CHECK(names.contains("test.i"));
  CHECK(names.contains("test.j"));
  CHECK(names.contains("test.fh"));
  CHECK(names.contains("test.g"));
  CHECK(names.contains("test.h"));
  CHECK(names.contains("test.e"));
  CHECK(names.contains("test.w"));
  CHECK(names.contains("test.ModAlias"));

  CHECK(names.contains("test.f.local"));
  CHECK(names.contains("test.f.x"));
  CHECK(names.contains("test.f.y"));
  CHECK(names.contains("test.f.z"));
  CHECK(names.contains("test.f.q"));
  CHECK(names.contains("test.f.L"));
}

TEST_CASE("PythonTSExtractor: global assignments bind to module scope") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-global";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "g = 0\n"
         "def f():\n"
         "    global g\n"
         "    g = 1\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  const auto module_g =
      std::count_if(res.nodes.begin(), res.nodes.end(), [](const Node &n) {
        return n.qualified_name == "test.g" && n.kind == NodeKind::Variable;
      });

  CHECK(module_g == 2);
  CHECK_FALSE(std::ranges::any_of(
      res.nodes, [](const Node &n) { return n.qualified_name == "test.f.g"; }));
}

TEST_CASE("PythonTSExtractor: __init__.py module naming") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-init";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo / "pkg");

  {
    std::ofstream(repo / "pkg" / "__init__.py") << "class C:\n    pass\n";
    std::ofstream(repo / "__init__.py") << "value = 1\n";
  }

  lang::ts::PythonTSExtractor ex(repo);

  auto package_res = ex.extract_syn(repo / "pkg" / "__init__.py");
  auto root_res = ex.extract_syn(repo / "__init__.py");

  std::filesystem::remove_all(repo);

  REQUIRE(package_res.nodes.size() == 1);
  CHECK(package_res.nodes[0].qualified_name == "pkg.C");

  REQUIRE(root_res.nodes.size() == 1);
  CHECK(root_res.nodes[0].qualified_name == "value");
}

TEST_CASE("PythonTSExtractor: async decorated and nested definitions") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-decorated";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "@decorator\n"
         "async def outer():\n"
         "    def inner(): pass\n"
         "    class Inner:\n"
         "        def method(self): pass\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  REQUIRE(res.nodes.size() == 5);

  CHECK(res.nodes[0].kind == NodeKind::Function);
  CHECK(res.nodes[0].qualified_name == "test.outer");

  CHECK(res.nodes[1].kind == NodeKind::Function);
  CHECK(res.nodes[1].qualified_name == "test.outer.inner");

  CHECK(res.nodes[2].kind == NodeKind::Class);
  CHECK(res.nodes[2].qualified_name == "test.outer.Inner");

  CHECK(res.nodes[3].kind == NodeKind::Method);
  CHECK(res.nodes[3].qualified_name == "test.outer.Inner.method");

  CHECK(res.nodes[4].kind == NodeKind::Parameter);
  CHECK(res.nodes[4].qualified_name == "test.outer.Inner.method.self");
}

TEST_CASE("PythonTSExtractor: local edges and unresolved refs") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-syn-facts";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "class Base:\n"
         "    pass\n"
         "class C(Base):\n"
         "    class_var = 1\n"
         "    def m(self, x):\n"
         "        self.helper()\n"
         "        free(x)\n"
         "    def helper(self):\n"
         "        pass\n"
         "def free(x):\n"
         "    pass\n"
         "free(1)\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto res = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  auto index_of = [&](std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < res.nodes.size(); ++i) {
      if (res.nodes[i].qualified_name == qualified_name)
        return i;
    }

    return kInvalidNodeId;
  };

  auto has_local_edge = [&](std::string_view parent, std::string_view child) {
    return std::ranges::any_of(
        res.local_edges, [&](const lang::ts::LocalEdge &e) {
          return e.src_local == index_of(parent) &&
                 e.dst_local == index_of(child) && e.kind == EdgeKind::Contains;
        });
  };

  CHECK(res.local_edges.size() == 7);

  CHECK(has_local_edge("test.C", "test.C.class_var"));
  CHECK(has_local_edge("test.C", "test.C.m"));
  CHECK(has_local_edge("test.C.m", "test.C.m.self"));
  CHECK(has_local_edge("test.C.m", "test.C.m.x"));
  CHECK(has_local_edge("test.C", "test.C.helper"));
  CHECK(has_local_edge("test.C.helper", "test.C.helper.self"));
  CHECK(has_local_edge("test.free", "test.free.x"));

  CHECK_FALSE(has_local_edge("test", "test.free"));
  CHECK_FALSE(has_local_edge("test.C.m", "test.C.class_var"));

  auto has_raw_ref = [&](NodeId src, std::string_view target, EdgeKind kind,
                         std::uint64_t line) {
    return std::ranges::any_of(
        res.unresolved_refs, [&](const lang::ts::RawRef &r) {
          return r.src_local == src && r.target == target && r.kind == kind &&
                 r.location.line == line;
        });
  };

  CHECK(res.unresolved_refs.size() == 5);

  CHECK(has_raw_ref(index_of("test.C"), "Base", EdgeKind::Inherits, 3));
  CHECK(has_raw_ref(index_of("test.C.m"), "self.helper", EdgeKind::Calls, 6));
  CHECK(has_raw_ref(index_of("test.C.m"), "free", EdgeKind::Calls, 7));
  CHECK(has_raw_ref(kInvalidNodeId, "free", EdgeKind::Calls, 12));
  CHECK(has_raw_ref(index_of("test.C.m"), "x", EdgeKind::References, 7));
}

TEST_CASE("PythonTSExtractor: extract_sema resolves calls and inheritance") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-sema";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "class Base:\n"
         "    pass\n"
         "class C(Base):\n"
         "    def run(self):\n"
         "        self.helper()\n"
         "        helper()\n"
         "        C.helper()\n"
         "        Base()\n"
         "        missing()\n"
         "    def helper(self):\n"
         "        pass\n"
         "def helper():\n"
         "    pass\n"
         "helper()\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);

  Graph graph;
  std::vector<NodeId> local_to_global;
  const NodeId file_node =
      add_syn_to_graph(graph, repo, file, syn, local_to_global);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, file, syn);

  std::filesystem::remove_all(repo);

  auto local_index = [&](std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < syn.nodes.size(); ++i) {
      if (syn.nodes[i].qualified_name == qualified_name)
        return i;
    }

    return kInvalidNodeId;
  };

  auto global_index = [&](std::string_view qualified_name) -> NodeId {
    auto ids = graph.find_exact(qualified_name);
    REQUIRE(ids.size() == 1);
    return ids.front();
  };

  auto has_edge = [&](NodeId src_local, std::string_view dst_name,
                      EdgeKind kind) {
    const NodeId dst = global_index(dst_name);

    return std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == src_local && edge.dst == dst &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge(local_index("test.C"), "test.Base", EdgeKind::Inherits));
  CHECK(has_edge(local_index("test.C.run"), "test.C.helper", EdgeKind::Calls));
  CHECK(has_edge(local_index("test.C.run"), "test.helper", EdgeKind::Calls));
  CHECK(has_edge(local_index("test.C.run"), "test.Base", EdgeKind::Calls));
  CHECK(has_edge(kInvalidNodeId, "test.helper", EdgeKind::Calls));

  REQUIRE(sema.unresolved_refs.size() == 1);
  CHECK(sema.unresolved_refs[0].target == "missing");
  CHECK(sema.unresolved_refs[0].kind == EdgeKind::Calls);

  // The module-level source maps to the file node.
  CHECK(file_node != kInvalidNodeId);
  CHECK(local_to_global.size() == syn.nodes.size());
}

TEST_CASE("PythonTSExtractor: extract_sema resolves unique cross-file calls") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-sema-cross";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto a_file = repo / "a.py";
  auto b_file = repo / "b.py";

  {
    std::ofstream(a_file) << "def shared():\n"
                             "    pass\n";
    std::ofstream(b_file) << "def use():\n"
                             "    shared()\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto a_syn = ex.extract_syn(a_file);
  auto b_syn = ex.extract_syn(b_file);

  Graph graph;
  std::vector<NodeId> a_ids;
  std::vector<NodeId> b_ids;

  add_syn_to_graph(graph, repo, a_file, a_syn, a_ids);
  add_syn_to_graph(graph, repo, b_file, b_syn, b_ids);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, b_file, b_syn);

  auto shared = graph.find_exact("a.shared");
  REQUIRE(shared.size() == 1);

  CHECK(sema.unresolved_refs.empty());
  CHECK(std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
    return edge.src_local == 0 && edge.dst == shared.front() &&
           edge.kind == EdgeKind::Calls;
  }));

  std::filesystem::remove_all(repo);
}

TEST_CASE("PythonTSExtractor: import facts") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-imports";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";

  {
    std::ofstream f(file);
    f << "import a\n"
         "import a.b as m\n"
         "from pkg import C, func as f\n"
         "from .mod import x as y\n"
         "from .. import z\n"
         "from pkg import *\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);

  std::filesystem::remove_all(repo);

  REQUIRE(syn.imports.size() == 7);

  CHECK(syn.imports[0].module == "a");
  CHECK(syn.imports[0].location.line == 1);
  CHECK(syn.imports[0].location.column == 0);

#ifdef _WIN32
  CHECK(syn.imports[0].default_snippet == "import a\r\n");
#else
  CHECK(syn.imports[0].default_snippet == "import a\n");
#endif // _WIN32

  CHECK(syn.imports[0].name.empty());
  CHECK(syn.imports[0].alias.empty());
  CHECK_FALSE(syn.imports[0].is_from);

  CHECK(syn.imports[1].module == "a.b");
  CHECK(syn.imports[1].alias == "m");
  CHECK_FALSE(syn.imports[1].is_from);

  CHECK(syn.imports[2].module == "pkg");
  CHECK(syn.imports[2].location.line == 3);
  CHECK(syn.imports[1].location.line == 2);

#ifdef _WIN32
  CHECK(syn.imports[2].default_snippet == "from pkg import C, func as f\r\n");
#else
  CHECK(syn.imports[2].default_snippet == "from pkg import C, func as f\n");
#endif // _WIN32

  CHECK(syn.imports[2].name == "C");
  CHECK(syn.imports[2].is_from);

  CHECK(syn.imports[3].module == "pkg");
  CHECK(syn.imports[3].name == "func");
  CHECK(syn.imports[3].alias == "f");

  CHECK(syn.imports[4].module == "mod");
  CHECK(syn.imports[4].level == 1);
  CHECK(syn.imports[4].name == "x");
  CHECK(syn.imports[4].alias == "y");

  CHECK(syn.imports[5].module.empty());
  CHECK(syn.imports[5].level == 2);
  CHECK(syn.imports[5].name == "z");

  CHECK(syn.imports[6].module == "pkg");
  CHECK(syn.imports[6].name == "*");
}

TEST_CASE("PythonTSExtractor: extract_sema resolves imports and references") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-sema-imports";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo / "pkg");

  auto init_file = repo / "pkg" / "__init__.py";
  auto base_file = repo / "pkg" / "base.py";
  auto util_file = repo / "pkg" / "util.py";
  auto app_file = repo / "app.py";

  std::ofstream{init_file};
  std::ofstream(base_file) << "class Base:\n"
                              "    pass\n";
  std::ofstream(util_file) << "def helper():\n"
                              "    pass\n";
  std::ofstream(app_file) << "from pkg.base import Base\n"
                             "from pkg import util\n"
                             "from pkg import INIT_VALUE\n"
                             "import pkg.util as u\n"
                             "\n"
                             "class C(Base):\n"
                             "    def run(self):\n"
                             "        util.helper()\n"
                             "        u.helper()\n"
                             "        helper_ref = Base\n"
                             "        return helper_ref\n";

  lang::ts::PythonTSExtractor ex(repo);

  auto init_syn = ex.extract_syn(init_file);
  auto base_syn = ex.extract_syn(base_file);
  auto util_syn = ex.extract_syn(util_file);
  auto app_syn = ex.extract_syn(app_file);

  Graph graph;
  std::vector<NodeId> init_ids;
  std::vector<NodeId> base_ids;
  std::vector<NodeId> util_ids;
  std::vector<NodeId> app_ids;

  const NodeId init_node =
      add_syn_to_graph(graph, repo, init_file, init_syn, init_ids);
  const NodeId base_node =
      add_syn_to_graph(graph, repo, base_file, base_syn, base_ids);
  const NodeId util_node =
      add_syn_to_graph(graph, repo, util_file, util_syn, util_ids);
  const NodeId app_node =
      add_syn_to_graph(graph, repo, app_file, app_syn, app_ids);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, app_file, app_syn);

  std::filesystem::remove_all(repo);

  auto global_index = [&](std::string_view qualified_name) -> NodeId {
    auto ids = graph.find_exact(qualified_name);
    REQUIRE(ids.size() == 1);
    return ids.front();
  };

  auto local_index = [&](std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < app_syn.nodes.size(); ++i) {
      if (app_syn.nodes[i].qualified_name == qualified_name)
        return i;
    }

    return kInvalidNodeId;
  };

  auto has_edge = [&](NodeId src_local, NodeId dst, EdgeKind kind) {
    return std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == src_local && edge.dst == dst &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge(kInvalidNodeId, base_node, EdgeKind::Imports));
  CHECK(has_edge(kInvalidNodeId, init_node, EdgeKind::Imports));
  CHECK(has_edge(kInvalidNodeId, util_node, EdgeKind::Imports));

  CHECK(has_edge(local_index("app.C"), global_index("pkg.base.Base"),
                 EdgeKind::Inherits));
  CHECK(has_edge(local_index("app.C.run"), global_index("pkg.util.helper"),
                 EdgeKind::Calls));
  CHECK(has_edge(local_index("app.C.run"), global_index("pkg.base.Base"),
                 EdgeKind::References));
  CHECK(has_edge(local_index("app.C.run"), global_index("app.C.run.helper_ref"),
                 EdgeKind::References));

  CHECK(app_node != kInvalidNodeId);
}

TEST_CASE("PythonTSExtractor: sema preserves multiple call locations") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-call-locations";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";
  {
    std::ofstream f(file);
    f << "def target():\n"
         "    pass\n"
         "\n"
         "def caller():\n"
         "    target()\n"
         "    target()\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);
  Graph graph;
  std::vector<NodeId> local_to_global;
  add_syn_to_graph(graph, repo, file, syn, local_to_global);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, file, syn);

  std::filesystem::remove_all(repo);

  NodeId caller_local = kInvalidNodeId;
  for (NodeId i = 0; i < syn.nodes.size(); ++i) {
    if (syn.nodes[i].qualified_name == "test.caller")
      caller_local = i;
  }
  REQUIRE(caller_local != kInvalidNodeId);
  REQUIRE(graph.find_exact("test.target").size() == 1);
  const NodeId target = graph.find_exact("test.target").front();

  std::vector<lang::ts::SemaEdge> calls;
  for (const auto &edge : sema.edges) {
    if (edge.src_local == caller_local && edge.dst == target &&
        edge.kind == EdgeKind::Calls)
      calls.push_back(edge);
  }

  REQUIRE(calls.size() == 2);
  CHECK(calls[0].location.line == 5);
  CHECK(calls[0].location.column == 4);

#ifdef _WIN32
  CHECK(calls[0].default_snippet == "    target()\r\n");
#else
  CHECK(calls[0].default_snippet == "    target()\n");
#endif // _WIN32

  CHECK(calls[1].location.line == 6);
  CHECK(calls[1].location.column == 4);

#ifdef _WIN32
  CHECK(calls[1].default_snippet == "    target()\r\n");
#else
  CHECK(calls[1].default_snippet == "    target()\n");
#endif // _WIN32
}

TEST_CASE("PythonTSExtractor: extracts declaration modifiers") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-modifiers";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";
  {
    std::ofstream f(file);
    f << "import abc\n"
         "import typing\n"
         "\n"
         "class Child:\n"
         "    @staticmethod\n"
         "    def static_method():\n"
         "        pass\n"
         "\n"
         "    @abc.abstractmethod\n"
         "    def abstract_method(self):\n"
         "        pass\n"
         "\n"
         "    @typing.override\n"
         "    def overridden(self):\n"
         "        pass\n"
         "\n"
         "    async def coro(self):\n"
         "        pass\n"
         "\n"
         "@typing.overload\n"
         "def parse(value):\n"
         "    ...\n"
         "\n"
         "@typing.overload\n"
         "def parse(value, strict):\n"
         "    ...\n"
         "\n"
         "def parse(value, strict=False):\n"
         "    return value\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);
  std::filesystem::remove_all(repo);

  auto find_node = [&](std::string_view qualified_name) -> const Node * {
    for (const Node &node : syn.nodes) {
      if (node.qualified_name == qualified_name)
        return &node;
    }
    return nullptr;
  };

  const Node *static_method = find_node("test.Child.static_method");
  REQUIRE(static_method != nullptr);
  CHECK(static_method->modifiers.is_static);
  CHECK_FALSE(static_method->modifiers.is_abstract);

  const Node *abstract_method = find_node("test.Child.abstract_method");
  REQUIRE(abstract_method != nullptr);
  CHECK(abstract_method->modifiers.is_abstract);

  const Node *overridden = find_node("test.Child.overridden");
  REQUIRE(overridden != nullptr);
  CHECK(overridden->modifiers.is_override);

  const Node *coro = find_node("test.Child.coro");
  REQUIRE(coro != nullptr);
  CHECK(coro->modifiers.is_async);

  CHECK(static_method->visibility == Visibility::Unknown);
  CHECK(abstract_method->visibility == Visibility::Unknown);

  int overload_count = 0;
  int implementation_count = 0;
  for (const Node &node : syn.nodes) {
    if (node.qualified_name != "test.parse")
      continue;

    if (node.modifiers.is_overload)
      ++overload_count;
    else
      ++implementation_count;
  }

  CHECK(overload_count == 2);
  CHECK(implementation_count == 1);
}

TEST_CASE("PythonTSExtractor: extracts generic decorator metadata") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-decorators";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";
  {
    std::ofstream f(file);
    f << "@app.get(\"/\")\n"
         "@auth.require(\"admin\", role=\"editor\")\n"
         "def handler():\n"
         "    pass\n"
         "\n"
         "@dataclass(frozen=True)\n"
         "class Model:\n"
         "    @app.route(\"/value\")\n"
         "    @staticmethod\n"
         "    def value(self):\n"
         "        return 1\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);
  std::filesystem::remove_all(repo);

  auto find_node = [&](std::string_view qualified_name) -> const Node * {
    for (const Node &node : syn.nodes) {
      if (node.qualified_name == qualified_name)
        return &node;
    }
    return nullptr;
  };

  const Node *handler = find_node("test.handler");
  REQUIRE(handler != nullptr);
  REQUIRE(handler->decorators.size() == 2);
  CHECK(handler->decorators[0].name == "app.get");
  CHECK(handler->decorators[0].args == "\"/\"");
  CHECK(handler->decorators[0].line == 1);
  CHECK(handler->decorators[1].name == "auth.require");
  CHECK(handler->decorators[1].args == "\"admin\", role=\"editor\"");
  CHECK(handler->decorators[1].line == 2);

  const Node *model = find_node("test.Model");
  REQUIRE(model != nullptr);
  REQUIRE(model->decorators.size() == 1);
  CHECK(model->decorators[0].name == "dataclass");
  CHECK(model->decorators[0].args == "frozen=True");
  CHECK(model->decorators[0].line == 6);

  const Node *value = find_node("test.Model.value");
  REQUIRE(value != nullptr);
  REQUIRE(value->decorators.size() == 2);
  CHECK(value->decorators[0].name == "app.route");
  CHECK(value->decorators[0].args == "\"/value\"");
  CHECK(value->decorators[0].line == 8);
  CHECK(value->decorators[1].name == "staticmethod");
  CHECK(value->decorators[1].args.empty());
  CHECK(value->decorators[1].line == 9);
  CHECK(value->modifiers.is_static);

  const Node *self = find_node("test.Model.value.self");
  REQUIRE(self != nullptr);
  CHECK(self->decorators.empty());
}

TEST_CASE("PythonTSExtractor: resolves inferred instance and inherited calls") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-sema-instances";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";
  {
    std::ofstream f(file);
    f << "class Session:\n"
         "    def request(self):\n"
         "        pass\n"
         "    def get(self):\n"
         "        pass\n"
         "\n"
         "class BaseAdapter:\n"
         "    def send(self):\n"
         "        raise NotImplementedError\n"
         "\n"
         "class HTTPAdapter(BaseAdapter):\n"
         "    def send(self):\n"
         "        pass\n"
         "\n"
         "class Client:\n"
         "    def get_adapter(self) -> BaseAdapter:\n"
         "        raise NotImplementedError\n"
         "    def send(self):\n"
         "        adapter = self.get_adapter()\n"
         "        adapter.send()\n"
         "\n"
         "class Apply:\n"
         "    def agg(self):\n"
         "        pass\n"
         "\n"
         "class GroupByApply(Apply):\n"
         "    def run(self):\n"
         "        op = GroupByApply()\n"
         "        op.agg()\n"
         "\n"
         "class DataFrameGroupBy:\n"
         "    def aggregate(self):\n"
         "        pass\n"
         "    agg = aggregate\n"
         "    def run(self):\n"
         "        self.agg()\n"
         "\n"
         "def api_request():\n"
         "    with Session() as session:\n"
         "        session.request()\n"
         "\n"
         "def unknown(obj):\n"
         "    obj.get()\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);

  Graph graph;
  std::vector<NodeId> local_to_global;
  add_syn_to_graph(graph, repo, file, syn, local_to_global);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, file, syn);
  std::filesystem::remove_all(repo);

  auto local_index = [&](std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < syn.nodes.size(); ++i) {
      if (syn.nodes[i].qualified_name == qualified_name)
        return i;
    }
    return kInvalidNodeId;
  };

  auto global_index = [&](std::string_view qualified_name) -> NodeId {
    auto ids = graph.find_exact(qualified_name);
    REQUIRE(ids.size() == 1);
    return ids.front();
  };

  auto has_call = [&](std::string_view source, std::string_view target) {
    const NodeId src = local_index(source);
    const NodeId dst = global_index(target);

    return std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == src && edge.dst == dst &&
             edge.kind == EdgeKind::Calls;
    });
  };

  CHECK(has_call("test.api_request", "test.Session.request"));
  CHECK(has_call("test.Client.send", "test.HTTPAdapter.send"));
  CHECK(has_call("test.GroupByApply.run", "test.Apply.agg"));
  CHECK(
      has_call("test.DataFrameGroupBy.run", "test.DataFrameGroupBy.aggregate"));

  const NodeId unknown = local_index("test.unknown");
  const NodeId session_get = global_index("test.Session.get");
  const NodeId session_request = global_index("test.Session.request");
  CHECK(std::none_of(sema.edges.begin(), sema.edges.end(),
                     [&](const lang::ts::SemaEdge &edge) {
                       return edge.src_local == unknown &&
                              edge.kind == EdgeKind::Calls &&
                              (edge.dst == session_get ||
                               edge.dst == session_request);
                     }));
}

TEST_CASE("PythonTSExtractor: from-import attributes submodules correctly") {
  auto repo =
      std::filesystem::temp_directory_path() / "qdcg-ts-import-attribution";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo / "pkg");

  auto init_file = repo / "pkg" / "__init__.py";
  auto types_file = repo / "pkg" / "_types.py";
  auto session_file = repo / "pkg" / "sessions.py";

  std::ofstream{init_file};
  std::ofstream(types_file) << "def is_prepared():\n"
                               "    pass\n";
  std::ofstream(session_file) << "from . import _types as _t\n"
                                 "from pkg import not_a_submodule\n"
                                 "\n"
                                 "def run():\n"
                                 "    _t.is_prepared()\n";

  lang::ts::PythonTSExtractor ex(repo);
  auto init_syn = ex.extract_syn(init_file);
  auto types_syn = ex.extract_syn(types_file);
  auto session_syn = ex.extract_syn(session_file);

  Graph graph;
  std::vector<NodeId> init_ids;
  std::vector<NodeId> types_ids;
  std::vector<NodeId> session_ids;

  const NodeId init_node =
      add_syn_to_graph(graph, repo, init_file, init_syn, init_ids);
  const NodeId types_node =
      add_syn_to_graph(graph, repo, types_file, types_syn, types_ids);
  add_syn_to_graph(graph, repo, session_file, session_syn, session_ids);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, session_file, session_syn);
  std::filesystem::remove_all(repo);

  auto has_import_at_line = [&](NodeId dst, std::uint64_t line) {
    return std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == kInvalidNodeId && edge.dst == dst &&
             edge.kind == EdgeKind::Imports && edge.location.line == line;
    });
  };

  CHECK(has_import_at_line(types_node, 1));
  CHECK_FALSE(has_import_at_line(init_node, 1));
  CHECK(has_import_at_line(init_node, 2));
  CHECK_FALSE(has_import_at_line(types_node, 2));

  const NodeId run_local = [&]() -> NodeId {
    for (NodeId i = 0; i < session_syn.nodes.size(); ++i) {
      if (session_syn.nodes[i].qualified_name == "pkg.sessions.run")
        return i;
    }
    return kInvalidNodeId;
  }();
  const NodeId is_prepared = [&]() -> NodeId {
    for (NodeId id : graph.find_exact("pkg._types.is_prepared")) {
      const Node *node = graph.node(id);
      if (node && node->kind == NodeKind::Function)
        return id;
    }
    return kInvalidNodeId;
  }();

  CHECK(std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
    return edge.src_local == run_local && edge.dst == is_prepared &&
           edge.kind == EdgeKind::Calls;
  }));
}

TEST_CASE("PythonTSExtractor: resolves source-root import prefixes") {
  auto repo =
      std::filesystem::temp_directory_path() / "qdcg-ts-src-layout-imports";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo / "src" / "pkg");
  std::filesystem::create_directories(repo / "tests");

  auto init_file = repo / "src" / "pkg" / "__init__.py";
  auto types_file = repo / "src" / "pkg" / "_types.py";
  auto models_file = repo / "src" / "pkg" / "models.py";
  auto runner_file = repo / "src" / "pkg" / "runner.py";
  auto test_file = repo / "tests" / "test_app.py";

  std::ofstream{init_file};
  std::ofstream(types_file) << "def is_prepared():\n"
                               "    pass\n";
  std::ofstream(models_file) << "class PreparedRequest:\n"
                                "    def prepare(self):\n"
                                "        pass\n";
  std::ofstream(runner_file) << "import pkg.models\n"
                                "from pkg.models import PreparedRequest\n"
                                "from . import _types as _t\n"
                                "\n"
                                "def run():\n"
                                "    p = PreparedRequest()\n"
                                "    p.prepare()\n"
                                "    q = pkg.models.PreparedRequest()\n"
                                "    q.prepare()\n"
                                "    _t.is_prepared()\n";
  std::ofstream(test_file) << "from pkg.models import PreparedRequest\n"
                              "\n"
                              "def test_run():\n"
                              "    p = PreparedRequest()\n"
                              "    p.prepare()\n";

  lang::ts::PythonTSExtractor ex(repo);
  auto init_syn = ex.extract_syn(init_file);
  auto types_syn = ex.extract_syn(types_file);
  auto models_syn = ex.extract_syn(models_file);
  auto runner_syn = ex.extract_syn(runner_file);
  auto test_syn = ex.extract_syn(test_file);

  Graph graph;
  std::vector<NodeId> init_ids;
  std::vector<NodeId> types_ids;
  std::vector<NodeId> models_ids;
  std::vector<NodeId> runner_ids;
  std::vector<NodeId> test_ids;

  const NodeId init_node =
      add_syn_to_graph(graph, repo, init_file, init_syn, init_ids);
  const NodeId types_node =
      add_syn_to_graph(graph, repo, types_file, types_syn, types_ids);
  const NodeId models_node =
      add_syn_to_graph(graph, repo, models_file, models_syn, models_ids);
  add_syn_to_graph(graph, repo, runner_file, runner_syn, runner_ids);
  add_syn_to_graph(graph, repo, test_file, test_syn, test_ids);
  graph.build_indexes();

  auto runner_sema = ex.extract_sema(graph, runner_file, runner_syn);
  auto test_sema = ex.extract_sema(graph, test_file, test_syn);
  std::filesystem::remove_all(repo);

  auto local_index = [](const lang::ts::SynResult &syn,
                        std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < syn.nodes.size(); ++i) {
      if (syn.nodes[i].qualified_name == qualified_name)
        return i;
    }
    return kInvalidNodeId;
  };

  auto global_index = [&](std::string_view qualified_name) -> NodeId {
    auto ids = graph.find_exact(qualified_name);
    REQUIRE(ids.size() == 1);
    return ids.front();
  };

  auto has_edge = [](const std::vector<lang::ts::SemaEdge> &edges, NodeId src,
                     NodeId dst, EdgeKind kind, std::uint64_t line = 0) {
    return std::ranges::any_of(edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == src && edge.dst == dst && edge.kind == kind &&
             (line == 0 || edge.location.line == line);
    });
  };

  const NodeId prepare = global_index("src.pkg.models.PreparedRequest.prepare");
  const NodeId is_prepared = global_index("src.pkg._types.is_prepared");
  const NodeId runner_run = local_index(runner_syn, "src.pkg.runner.run");
  const NodeId test_run = local_index(test_syn, "tests.test_app.test_run");

  CHECK(has_edge(runner_sema.edges, kInvalidNodeId, models_node,
                 EdgeKind::Imports, 1));
  CHECK(has_edge(runner_sema.edges, kInvalidNodeId, models_node,
                 EdgeKind::Imports, 2));
  CHECK(has_edge(runner_sema.edges, kInvalidNodeId, types_node,
                 EdgeKind::Imports, 3));
  CHECK_FALSE(has_edge(runner_sema.edges, kInvalidNodeId, init_node,
                       EdgeKind::Imports, 3));
  CHECK(has_edge(runner_sema.edges, runner_run, prepare, EdgeKind::Calls));
  CHECK(has_edge(runner_sema.edges, runner_run, is_prepared, EdgeKind::Calls));

  CHECK(has_edge(test_sema.edges, kInvalidNodeId, models_node,
                 EdgeKind::Imports, 1));
  CHECK(has_edge(test_sema.edges, test_run, prepare, EdgeKind::Calls));
}

TEST_CASE("PythonTSExtractor: ambiguous source-root imports stay unresolved") {
  auto repo =
      std::filesystem::temp_directory_path() / "qdcg-ts-ambiguous-imports";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo / "src1" / "pkg");
  std::filesystem::create_directories(repo / "src2" / "pkg");

  auto first_file = repo / "src1" / "pkg" / "mod.py";
  auto second_file = repo / "src2" / "pkg" / "mod.py";
  auto app_file = repo / "app.py";

  std::ofstream(first_file) << "def target():\n"
                               "    pass\n";
  std::ofstream(second_file) << "def target():\n"
                                "    pass\n";
  std::ofstream(app_file) << "from pkg.mod import target\n"
                             "\n"
                             "def run():\n"
                             "    target()\n";

  lang::ts::PythonTSExtractor ex(repo);
  auto first_syn = ex.extract_syn(first_file);
  auto second_syn = ex.extract_syn(second_file);
  auto app_syn = ex.extract_syn(app_file);

  Graph graph;
  std::vector<NodeId> first_ids;
  std::vector<NodeId> second_ids;
  std::vector<NodeId> app_ids;

  add_syn_to_graph(graph, repo, first_file, first_syn, first_ids);
  add_syn_to_graph(graph, repo, second_file, second_syn, second_ids);
  add_syn_to_graph(graph, repo, app_file, app_syn, app_ids);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, app_file, app_syn);
  std::filesystem::remove_all(repo);

  CHECK(std::none_of(
      sema.edges.begin(), sema.edges.end(), [](const lang::ts::SemaEdge &edge) {
        return edge.kind == EdgeKind::Imports || edge.kind == EdgeKind::Calls;
      }));
}

TEST_CASE(
    "PythonTSExtractor: inference through wrappers, fields and parameters") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-py-inference";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto file = repo / "test.py";
  {
    std::ofstream f(file);
    f << "class Linter:\n"
         "    def verify_and_fix(self, text):\n"
         "        return text\n"
         "\n"
         "def verify_text(text, linter):\n"
         "    return linter.verify_and_fix(text)\n"
         "\n"
         "def lint_file(path, linter):\n"
         "    def read_and_verify_file():\n"
         "        return verify_text(path, linter=linter)\n"
         "    return read_and_verify_file()\n"
         "\n"
         "def run(linter):\n"
         "    return lint_file('a.py', linter)\n"
         "\n"
         "def test_caller():\n"
         "    return run(Linter())\n"
         "\n"
         "class AnnotatedService:\n"
         "    def run(self, linter: Linter):\n"
         "        return linter.verify_and_fix('x')\n"
         "\n"
         "class HTTPTransport:\n"
         "    def handle_request(self, request):\n"
         "        return request\n"
         "\n"
         "class Client:\n"
         "    def __init__(self):\n"
         "        self.transport = HTTPTransport()\n"
         "    def send(self, request):\n"
         "        return self.transport.handle_request(request)\n"
         "\n"
         "class AnnotatedClient:\n"
         "    transport: HTTPTransport\n"
         "    def send(self, request):\n"
         "        return self.transport.handle_request(request)\n"
         "\n"
         "class State:\n"
         "    def push(self):\n"
         "        return 1\n"
         "\n"
         "class CodePath:\n"
         "    def __init__(self):\n"
         "        self.internal = State()\n"
         "    def get_state(self):\n"
         "        return self.internal\n"
         "\n"
         "def process(code_path: CodePath):\n"
         "    state = code_path.get_state()\n"
         "    state.push()\n"
         "\n"
         "def helper(client):\n"
         "    return client.send('x')\n"
         "\n"
         "class ChildClient(Client):\n"
         "    def run(self):\n"
         "        return helper(self)\n"
         "\n"
         "class Base:\n"
         "    def handle(self):\n"
         "        return 1\n"
         "\n"
         "class Child(Base):\n"
         "    def run(self):\n"
         "        return helper_super(super())\n"
         "\n"
         "def helper_super(base):\n"
         "    return base.handle()\n"
         "\n"
         "class A:\n"
         "    def render(self):\n"
         "        return 1\n"
         "\n"
         "class B:\n"
         "    def render(self):\n"
         "        return 2\n"
         "\n"
         "def ambiguous(target):\n"
         "    return target.render()\n"
         "\n"
         "def test_ambiguous():\n"
         "    ambiguous(A())\n"
         "    ambiguous(B())\n";
  }

  lang::ts::PythonTSExtractor ex(repo);
  auto syn = ex.extract_syn(file);

  Graph graph;
  std::vector<NodeId> local_to_global;
  add_syn_to_graph(graph, repo, file, syn, local_to_global);
  graph.build_indexes();

  auto sema = ex.extract_sema(graph, file, syn);
  std::filesystem::remove_all(repo);

  auto local_index = [&](std::string_view qualified_name) -> NodeId {
    for (NodeId i = 0; i < syn.nodes.size(); ++i) {
      if (syn.nodes[i].qualified_name == qualified_name)
        return i;
    }
    return kInvalidNodeId;
  };

  auto global_index = [&](std::string_view qualified_name) -> NodeId {
    auto ids = graph.find_exact(qualified_name);
    REQUIRE(ids.size() == 1);
    return ids.front();
  };

  auto has_call = [&](std::string_view source, std::string_view target) {
    const NodeId src = local_index(source);
    const NodeId dst = global_index(target);

    return std::ranges::any_of(sema.edges, [&](const lang::ts::SemaEdge &edge) {
      return edge.src_local == src && edge.dst == dst &&
             edge.kind == EdgeKind::Calls;
    });
  };

  CHECK(has_call("test.test_caller", "test.run"));
  CHECK(has_call("test.run", "test.lint_file"));
  CHECK(has_call("test.lint_file", "test.lint_file.read_and_verify_file"));
  CHECK(has_call("test.lint_file.read_and_verify_file", "test.verify_text"));
  CHECK(has_call("test.verify_text", "test.Linter.verify_and_fix"));
  CHECK(has_call("test.AnnotatedService.run", "test.Linter.verify_and_fix"));

  CHECK(has_call("test.Client.send", "test.HTTPTransport.handle_request"));
  CHECK(has_call("test.AnnotatedClient.send",
                 "test.HTTPTransport.handle_request"));
  CHECK(has_call("test.process", "test.State.push"));
  CHECK(has_call("test.helper", "test.Client.send"));
  CHECK(has_call("test.ChildClient.run", "test.helper"));
  CHECK(has_call("test.Child.run", "test.helper_super"));
  CHECK(has_call("test.helper_super", "test.Base.handle"));

  const NodeId ambiguous = local_index("test.ambiguous");
  CHECK_FALSE(has_call("test.ambiguous", "test.A.render"));
  CHECK_FALSE(has_call("test.ambiguous", "test.B.render"));
  CHECK(ambiguous != kInvalidNodeId);
}

TEST_CASE("PythonTSExtractor: cross-file field and return inference") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-py-cross";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto write = [&](std::string_view name, std::string_view content) {
    std::ofstream(repo / name) << content;
  };

  write("linter.py", R"(class Linter:
    def verify_and_fix(self, text):
        return text
)");
  write("factory.py", R"(from linter import Linter

def make_linter():
    return Linter()
)");
  write("app.py", R"(from factory import make_linter

def run():
    linter = make_linter()
    return linter.verify_and_fix("x")
)");
  write("state.py", R"(class State:
    def push(self):
        return 1
)");
  write("path.py", R"(from state import State

class CodePath:
    def __init__(self):
        self.internal = State()

    def get_state(self):
        return self.internal
)");
  write("use.py", R"(from path import CodePath

def process(cp: CodePath):
    state = cp.get_state()
    state.push()

def run():
    return process(CodePath())
)");

  IndexOptions opts{repo, repo / ".qdcg", ""};
  auto update = build_full(opts);
  std::filesystem::remove_all(repo);

  REQUIRE(update.result.warnings.empty());
  Graph &graph = update.graph;

  auto has_edge = [&](std::string_view source, std::string_view target,
                      EdgeKind kind) {
    auto src_ids = graph.find_exact(source);
    auto dst_ids = graph.find_exact(target);

    REQUIRE(src_ids.size() == 1);
    REQUIRE(dst_ids.size() == 1);

    return std::ranges::any_of(graph.edges, [&](const Edge &edge) {
      return edge.src == src_ids.front() && edge.dst == dst_ids.front() &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge("factory.make_linter", "linter.Linter", EdgeKind::Calls));
  CHECK(has_edge("app.run", "factory.make_linter", EdgeKind::Calls));
  CHECK(has_edge("app.run", "linter.Linter.verify_and_fix", EdgeKind::Calls));
  CHECK(has_edge("use.process", "path.CodePath.get_state", EdgeKind::Calls));
  CHECK(has_edge("use.process", "state.State.push", EdgeKind::Calls));
  CHECK(has_edge("use.run", "use.process", EdgeKind::Calls));
}

TEST_CASE("PythonTSExtractor: cyclic cross-file inference terminates") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-py-cyclic";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto write = [&](std::string_view name, std::string_view content) {
    std::ofstream(repo / name) << content;
  };

  write("a.py", R"(from b import Helper

class Base:
    def __init__(self):
        self.helper = Helper()

    def run(self):
        return self.helper.work()
)");
  write("b.py", R"(from a import Base

class Helper:
    def work(self):
        return 1

def build():
    base = Base()
    return base.run()
)");

  IndexOptions opts{repo, repo / ".qdcg", ""};
  auto update = build_full(opts);
  std::filesystem::remove_all(repo);

  REQUIRE(update.result.warnings.empty());
  const Graph &graph = update.graph;

  auto has_edge = [&](std::string_view source, std::string_view target,
                      EdgeKind kind) {
    auto src_ids = graph.find_exact(source);
    auto dst_ids = graph.find_exact(target);

    REQUIRE(src_ids.size() == 1);
    REQUIRE(dst_ids.size() == 1);

    return std::ranges::any_of(graph.edges, [&](const Edge &edge) {
      return edge.src == src_ids.front() && edge.dst == dst_ids.front() &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge("b.build", "a.Base", EdgeKind::Calls));
  CHECK(has_edge("b.build", "a.Base.run", EdgeKind::Calls));
  CHECK(has_edge("a.Base.run", "b.Helper.work", EdgeKind::Calls));
}

TEST_CASE("PythonTSExtractor: parameters shadow outer bindings") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-py-shadow";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto write = [&](std::string_view name, std::string_view content) {
    std::ofstream(repo / name) << content;
  };

  write("app.py", R"(class A:
    def run(self):
        return 1

class B:
    def run(self):
        return 2

x = A()

def use(x):
    x.run()

def call_use():
    use(B())
)");

  IndexOptions opts{repo, repo / ".qdcg", ""};
  auto update = build_full(opts);
  std::filesystem::remove_all(repo);

  REQUIRE(update.result.warnings.empty());
  const Graph &graph = update.graph;

  auto has_edge = [&](std::string_view source, std::string_view target,
                      EdgeKind kind) {
    auto src_ids = graph.find_exact(source);
    auto dst_ids = graph.find_exact(target);

    REQUIRE(src_ids.size() == 1);
    REQUIRE(dst_ids.size() == 1);

    return std::ranges::any_of(graph.edges, [&](const Edge &edge) {
      return edge.src == src_ids.front() && edge.dst == dst_ids.front() &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge("app.use", "app.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge("app.use", "app.A.run", EdgeKind::Calls));
}

TEST_CASE("PythonTSExtractor: chained assignment binds all targets") {
  auto repo = std::filesystem::temp_directory_path() / "qdcg-ts-py-chain";
  std::filesystem::remove_all(repo);
  std::filesystem::create_directories(repo);

  auto write = [&](std::string_view name, std::string_view content) {
    std::ofstream(repo / name) << content;
  };

  write("app.py", R"(class A:
    def run(self):
        return 1

def use():
    a = b = A()
    a.run()
    b.run()
)");

  IndexOptions opts{repo, repo / ".qdcg", ""};
  auto update = build_full(opts);
  std::filesystem::remove_all(repo);

  REQUIRE(update.result.warnings.empty());
  const Graph &graph = update.graph;

  auto has_edge = [&](std::string_view source, std::string_view target,
                      EdgeKind kind) {
    auto src_ids = graph.find_exact(source);
    auto dst_ids = graph.find_exact(target);

    REQUIRE(src_ids.size() == 1);
    REQUIRE(dst_ids.size() == 1);

    return std::ranges::any_of(graph.edges, [&](const Edge &edge) {
      return edge.src == src_ids.front() && edge.dst == dst_ids.front() &&
             edge.kind == kind;
    });
  };

  CHECK(has_edge("app.use", "app.A.run", EdgeKind::Calls));
}
