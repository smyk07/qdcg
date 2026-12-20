#include "core/errors.hpp"
#include "core/graph.hpp"
#include "core/indexer.hpp"
#include "core/lang/languages.hpp"
#include "core/lang/ts/javascripttsextractor.hpp"
#include "core/manifest.hpp"
#include "core/query_engine.hpp"
#include "core/snapshot.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

using namespace qdcg::core;

namespace {

namespace fs = std::filesystem;

struct TempRepo {
  fs::path path;

  explicit TempRepo(std::string_view name) {
    path = fs::temp_directory_path() / ("qdcg-js-" + std::string(name));
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path);
  }

  ~TempRepo() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }

  void write(std::string_view relative, std::string_view content) const {
    const fs::path file = path / relative;
    fs::create_directories(file.parent_path());
    std::ofstream out(file);
    out << content;
  }
};

const Node *find_node(const Graph &graph, std::string_view qualified_name) {
  for (const Node &node : graph.nodes) {
    if (node.qualified_name == qualified_name)
      return &node;
  }

  return nullptr;
}

bool has_edge(const Graph &graph, std::string_view src_qname,
              std::string_view dst_qname, EdgeKind kind) {
  const Node *src = find_node(graph, src_qname);
  const Node *dst = find_node(graph, dst_qname);

  if (!src || !dst)
    return false;

  return std::ranges::any_of(graph.edges, [&](const Edge &edge) {
    return edge.src == src->id && edge.dst == dst->id && edge.kind == kind;
  });
}

std::set<std::string> node_names(const nlohmann::ordered_json &response,
                                 std::string_view key = "nodes") {
  std::set<std::string> out;

  for (const auto &node : response["results"][std::string(key)])
    out.insert(node["qualified_name"].get<std::string>());

  return out;
}

void write_demo_repo(const TempRepo &repo) {
  repo.write("src/math.js", R"(export function add(a, b) {
  return a + b;
}

export class Calculator {
  constructor() {
    this.engine = new Engine();
  }

  add(x) {
    return add(x, 1) + this.engine.compute(x);
  }

  static create() {
    return new Calculator();
  }
}

export class Engine {
  compute(x) {
    return x;
  }
}
)");

  repo.write("src/factory.js", R"(import { add, Calculator } from "./math";

export function compute(v) {
  return add(v, 2);
}

export function make() {
  const calc = new Calculator();
  return calc.add(3);
}

export class Base {
  run() {
    return 1;
  }
}

export class Child extends Base {
  run() {
    return super.run();
  }
}

export function shadowed(add) {
  return add(1);
}

export function localShadow() {
  const add = () => 2;
  return add();
}

export function hoisted() {
  return later();
}

function later() {
  return 1;
}

export const alias = Calculator;

export function fromAlias() {
  const C = alias;
  const c = new C();
  return c.add(4);
}
)");

  repo.write("src/barrel.js", R"(export { add } from "./math";
export { Calculator as Calc } from "./math";
export * from "./factory";
)");

  repo.write("src/reexport.js", R"(import { add as plus } from "./math";
export { plus as add };
)");

  repo.write("src/reexport_barrel.js", R"(export { add } from "./reexport";
)");

  repo.write("src/use_reexport.js", R"(import { add } from "./reexport_barrel";

export function useAdd(v) {
  return add(v, 5);
}
)");

  repo.write("src/cycle_a.js", R"(export * from "./cycle_b";
)");

  repo.write("src/cycle_b.js", R"(export * from "./cycle_a";
)");

  repo.write("src/use_cycle.js", R"(import { missing } from "./cycle_a";

export function useMissing() {
  return missing();
}
)");

  repo.write("src/ambiguous_a.js", R"(export function dup() {
  return 1;
}
)");

  repo.write("src/ambiguous_b.js", R"(export function dup() {
  return 2;
}
)");

  repo.write("src/ambiguous_barrel.js", R"(export * from "./ambiguous_a";
export * from "./ambiguous_b";
)");

  repo.write("src/use_ambiguous.js",
             R"(import { dup } from "./ambiguous_barrel";

export function callDup() {
  return dup();
}
)");

  repo.write("src/default.js", R"(export default class Widget {
  draw() {
    return 1;
  }
}
)");

  repo.write("src/use_default.js", R"(import Widget from "./default";

export function build() {
  const widget = new Widget();
  return widget.draw();
}
)");

  repo.write("src/default_fn.js", R"(export default function greet() {
  return 1;
}
)");

  repo.write("src/use_default_fn.js", R"(import hello from "./default_fn";

export function callGreet() {
  return hello();
}
)");

  repo.write("src/components/Button.jsx", R"(export function Button({ label }) {
  return <button>{label}</button>;
}

export class Panel {
  render() {
    return <Button label="panel" />;
  }
}
)");

  repo.write("src/components/App.jsx", R"(import { Button } from "./Button";
import * as UI from "./Button";

export function App() {
  return <div><Button label="x" /><UI.Button /></div>;
}
)");

  repo.write("src/app.js",
             R"(import { add, Calc, compute, Child } from "./barrel";
import * as math from "./math";

export const total = (v) => add(v, 1);

export function run(v) {
  const c = new Calc();
  const child = new Child();
  return compute(v) + c.add(v) + math.add(v, 3) + child.run();
}

export function localObj() {
  const obj = { helper() { return 1; } };
  return obj.helper();
}
)");

  repo.write("src/service.js", R"(export class Worker {
  run() {
    return 1;
  }
}

export class Service {
  worker = new Worker();

  start() {
    return this.worker.run();
  }
}
)");
}

void write_commonjs_repo(const TempRepo &repo) {
  repo.write("lib/format.js", R"(exports.format = function (value) {
  return String(value);
};
)");

  repo.write("lib/utils.js", R"(var format = require('./format').format;

exports.normalize = function (value) {
  return format(value);
};
)");

  repo.write("lib/view.js", R"(var { normalize } = require('./utils');

function View(name) {
  this.name = name;
  this.lookup(name);
}

View.prototype.lookup = function lookup(name) {
  return this.resolve(name);
};

View.prototype.resolve = function (name) {
  return normalize(name);
};

View.prototype.render = function render() {
  return this.lookup(this.name);
};

module.exports = View;
)");

  repo.write("lib/app.js", R"(var View = require('./view');
var { normalize } = require('./utils');

var app = exports = module.exports = {};

app.render = function render(name) {
  var view;
  view = new View(name);
  return tryRender(view);
};

app.enabled = function enabled(setting) {
  return this.set(setting, true);
};

app.set = function set(setting, value) {
  this.settings = this.settings || {};
  this.settings[setting] = value;
  return this;
};

function tryRender(view) {
  return view.render();
}

app.normalize = function (name) {
  return normalize(name);
};
)");

  repo.write("lib/factory.js", R"(var View = require('./view');

function createView(name) {
  var view = new View(name);
  return view;
}

function useFactory() {
  var v = createView('x');
  return v.render();
}

exports.createView = createView;
exports.useFactory = useFactory;
)");

  repo.write("lib/index.js", R"(module.exports = require('./app');
)");

  repo.write("lib/consumer.js", R"(var app = require('./index');

exports.open = function () {
  return app.render('home');
};
)");

  repo.write("lib/objects.js", R"(var View = require('./view');

function make(name) {
  var view = new View(name);
  return view;
}

function open(name) {
  var view = make(name);
  return view.render();
}

module.exports = {
  make: make,
  open: open,
  render(name) {
    var view = make(name);
    return view.render();
  },
  create: (name) => make(name)
};
)");

  repo.write("lib/object_consumer.js", R"(var objects = require('./objects');

exports.run = function (name) {
  return objects.open(name);
};

exports.render = function (name) {
  return objects.render(name);
};
)");

  repo.write("index.js", R"(module.exports = require('./lib/index');
)");

  repo.write("test/root_consumer.js", R"(var app = require('../');

exports.open = function () {
  return app.render('root');
};
)");

  repo.write("lib/ambig.js", R"(function A() {}
A.prototype.render = function () {
  return 1;
};

function B() {}
B.prototype.render = function () {
  return 2;
};

function callRender(target) {
  return target.render();
}

function useTargets() {
  return [callRender(new A()), callRender(new B())];
}

exports.callRender = callRender;
exports.useTargets = useTargets;
)");
}

Graph build_repo_graph(const TempRepo &repo) {
  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);

  REQUIRE(update.result.warnings.empty());
  REQUIRE(update.result.status == BuildStatus::Built);

  return std::move(update.graph);
}

} // namespace

TEST_CASE("JavaScriptTSExtractor: declarations, scopes, modifiers and calls") {
  TempRepo repo("syntax-declarations");
  repo.write("test.js", R"(const arrow = (a, b = 1) => a + b;
function greet(name) {
  return name;
}
async function fetchData(url) {}
class Base {}
class Service extends Base {
  #privateField = 1;
  handler = (event) => event;
  static async create(id) {
    const svc = new Service();
    return svc;
  }
}
const obj = {
  method(x) { return x; },
  fn: (y) => y,
};
)");

  lang::ts::JavaScriptTSExtractor extractor(repo.path);
  auto res = extractor.extract_syn(repo.path / "test.js");

  auto node = [&](std::string_view qname) -> const Node * {
    for (const Node &candidate : res.nodes) {
      if (candidate.qualified_name == qname)
        return &candidate;
    }

    return nullptr;
  };

  REQUIRE(node("test.arrow") != nullptr);
  CHECK(node("test.arrow")->kind == NodeKind::Function);
  CHECK(node("test.arrow")->start_line == 1);
  CHECK(node("test.arrow.a") != nullptr);
  CHECK(node("test.arrow.a")->kind == NodeKind::Parameter);
  CHECK(node("test.arrow.b") != nullptr);

  REQUIRE(node("test.greet") != nullptr);
  CHECK(node("test.greet")->kind == NodeKind::Function);
  CHECK(node("test.greet.name") != nullptr);

  REQUIRE(node("test.fetchData") != nullptr);
  CHECK(node("test.fetchData")->modifiers.is_async == true);
  CHECK(node("test.fetchData.url") != nullptr);

  REQUIRE(node("test.Base") != nullptr);
  CHECK(node("test.Base")->kind == NodeKind::Class);

  REQUIRE(node("test.Service") != nullptr);
  CHECK(node("test.Service")->kind == NodeKind::Class);

  REQUIRE(node("test.Service.#privateField") != nullptr);
  CHECK(node("test.Service.#privateField")->kind == NodeKind::Variable);
  CHECK(node("test.Service.#privateField")->visibility == Visibility::Private);

  REQUIRE(node("test.Service.handler") != nullptr);
  CHECK(node("test.Service.handler")->kind == NodeKind::Method);
  CHECK(node("test.Service.handler.event") != nullptr);

  REQUIRE(node("test.Service.create") != nullptr);
  CHECK(node("test.Service.create")->kind == NodeKind::Method);
  CHECK(node("test.Service.create")->modifiers.is_static == true);
  CHECK(node("test.Service.create")->modifiers.is_async == true);
  CHECK(node("test.Service.create.id") != nullptr);
  CHECK(node("test.Service.create.svc") != nullptr);
  CHECK(node("test.Service.create.svc")->kind == NodeKind::Variable);

  REQUIRE(node("test.obj") != nullptr);
  CHECK(node("test.obj")->kind == NodeKind::Variable);
  REQUIRE(node("test.obj.method") != nullptr);
  CHECK(node("test.obj.method")->kind == NodeKind::Method);
  CHECK(node("test.obj.method.x") != nullptr);
  REQUIRE(node("test.obj.fn") != nullptr);
  CHECK(node("test.obj.fn")->kind == NodeKind::Method);
  CHECK(node("test.obj.fn.y") != nullptr);

  bool inherits_base = false;
  bool calls_service = false;

  for (const auto &ref : res.unresolved_refs) {
    if (ref.kind == EdgeKind::Inherits && ref.target == "Base") {
      inherits_base = true;
      const Node &service = res.nodes[ref.src_local];
      CHECK(service.qualified_name == "test.Service");
      CHECK(ref.location.line == 7);
    }

    if (ref.kind == EdgeKind::Calls && ref.target == "Service") {
      calls_service = true;
      const Node &caller = res.nodes[ref.src_local];
      CHECK(caller.qualified_name == "test.Service.create");
      CHECK(ref.location.line == 11);
    }
  }

  CHECK(inherits_base);
  CHECK(calls_service);

  auto has_local_edge = [&](std::string_view src, std::string_view dst) {
    const Node *src_node = node(src);
    const Node *dst_node = node(dst);
    REQUIRE(src_node != nullptr);
    REQUIRE(dst_node != nullptr);

    const NodeId src_id = static_cast<NodeId>(src_node - res.nodes.data());
    const NodeId dst_id = static_cast<NodeId>(dst_node - res.nodes.data());

    return std::ranges::any_of(res.local_edges, [&](const auto &edge) {
      return edge.src_local == src_id && edge.dst_local == dst_id &&
             edge.kind == EdgeKind::Contains;
    });
  };

  CHECK(has_local_edge("test.Service", "test.Service.create"));
  CHECK(has_local_edge("test.Service.create", "test.Service.create.svc"));
  CHECK(has_local_edge("test.Service.create", "test.Service.create.id"));
  CHECK(has_local_edge("test.obj", "test.obj.method"));
}

TEST_CASE(
    "JavaScriptTSExtractor: imports, exports, destructuring and JSX refs") {
  TempRepo repo("syntax-imports-jsx");
  repo.write("test.jsx", R"(import Default, { a, b as c } from "./mod";
import * as ns from "./ns";
import "./side";
export { x as y } from "./other";
export * from "./all";
export function render() {
  const { first: f, second = 2, ...rest } = data;
  const [head, ...tail] = list;
  return <div title={f}><Button value={c} /><ns.Panel /></div>;
}
)");

  lang::ts::JavaScriptTSExtractor extractor(repo.path);
  auto res = extractor.extract_syn(repo.path / "test.jsx");

  REQUIRE(res.imports.size() == 7);

  auto find_import = [&](std::string_view module, std::string_view name) {
    return std::find_if(res.imports.begin(), res.imports.end(),
                        [&](const auto &import) {
                          return import.module == module && import.name == name;
                        });
  };

  auto default_import = find_import("./mod", "default");
  REQUIRE(default_import != res.imports.end());
  CHECK(default_import->alias == "Default");

  auto named_a = find_import("./mod", "a");
  REQUIRE(named_a != res.imports.end());
  CHECK(named_a->alias.empty());

  auto named_b = find_import("./mod", "b");
  REQUIRE(named_b != res.imports.end());
  CHECK(named_b->alias == "c");

  auto namespace_import = find_import("./ns", "*");
  REQUIRE(namespace_import != res.imports.end());
  CHECK(namespace_import->alias == "ns");

  auto side_effect = find_import("./side", "");
  REQUIRE(side_effect != res.imports.end());
  CHECK(side_effect->alias.empty());

  auto reexport = find_import("./other", "x");
  REQUIRE(reexport != res.imports.end());
  CHECK(reexport->alias == "y");
  CHECK(reexport->is_reexport == true);

  auto star_reexport = find_import("./all", "*");
  REQUIRE(star_reexport != res.imports.end());
  CHECK(star_reexport->is_reexport == true);

  std::set<std::string> names;

  for (const Node &node : res.nodes)
    names.insert(node.qualified_name);

  CHECK(names.contains("test.render"));
  CHECK(names.contains("test.render.f"));
  CHECK(names.contains("test.render.second"));
  CHECK(names.contains("test.render.rest"));
  CHECK(names.contains("test.render.head"));
  CHECK(names.contains("test.render.tail"));

  std::set<std::string> refs;

  for (const auto &ref : res.unresolved_refs) {
    if (ref.kind == EdgeKind::References)
      refs.insert(ref.target);
  }

  CHECK(refs.contains("Button"));
  CHECK(refs.contains("ns.Panel"));
  CHECK(refs.contains("f"));
  CHECK(refs.contains("c"));
  CHECK_FALSE(refs.contains("div"));
}

TEST_CASE("JavaScriptTSExtractor: syntax errors and missing files throw") {
  TempRepo repo("syntax-errors");
  repo.write("broken.js", "function broken( {\n");
  repo.write("broken.jsx", "export const x = <div>;\n");

  lang::ts::JavaScriptTSExtractor extractor(repo.path);

  CHECK_THROWS_AS(extractor.extract_syn(repo.path / "broken.js"),
                  errors::extraction_error);
  CHECK_THROWS_AS(extractor.extract_syn(repo.path / "broken.jsx"),
                  errors::extraction_error);
  CHECK_THROWS_AS(extractor.extract_syn(repo.path / "missing.js"),
                  errors::extraction_error);
}

TEST_CASE("JavaScript language mapping: js and jsx share one language") {
  CHECK(lang::lang_from_extension(".js") == Lang::JavaScript);
  CHECK(lang::lang_from_extension(".jsx") == Lang::JavaScript);
  CHECK(lang::lang_from_extension(".ts") == Lang::Unspecified);
  CHECK(lang::lang_from_extension(".tsx") == Lang::Unspecified);
  CHECK(lang::is_supported_file(".js"));
  CHECK(lang::is_supported_file(".jsx"));
  CHECK_FALSE(lang::is_supported_file(".ts"));
}

TEST_CASE(
    "JavaScript semantics: calls, imports, barrels, inheritance and JSX") {
  TempRepo repo("semantics");
  write_demo_repo(repo);

  Graph graph = build_repo_graph(repo);

  REQUIRE(find_node(graph, "src.math.add") != nullptr);
  CHECK(find_node(graph, "src.math.add")->kind == NodeKind::Function);
  REQUIRE(find_node(graph, "src.math.Calculator") != nullptr);
  CHECK(find_node(graph, "src.math.Calculator")->kind == NodeKind::Class);
  REQUIRE(find_node(graph, "src.math.Calculator.add") != nullptr);
  CHECK(find_node(graph, "src.math.Calculator.add")->kind == NodeKind::Method);
  CHECK(find_node(graph, "src.math.Engine.compute") != nullptr);
  CHECK(find_node(graph, "src.app.total") != nullptr);
  CHECK(find_node(graph, "src.app.total")->kind == NodeKind::Function);

  CHECK(
      has_edge(graph, "src.factory.compute", "src.math.add", EdgeKind::Calls));
  CHECK(has_edge(graph, "src.factory.make", "src.math.Calculator",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.factory.make", "src.math.Calculator.add",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.math.Calculator.create", "src.math.Calculator",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.math.Calculator.add", "src.math.add",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.math.Calculator.add", "src.math.Engine.compute",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.math.Calculator.constructor", "src.math.Engine",
                 EdgeKind::Calls));

  CHECK(has_edge(graph, "src.app.total", "src.math.add", EdgeKind::Calls));
  CHECK(has_edge(graph, "src.app.run", "src.factory.compute", EdgeKind::Calls));
  CHECK(has_edge(graph, "src.app.run", "src.math.Calculator", EdgeKind::Calls));
  CHECK(has_edge(graph, "src.app.run", "src.math.Calculator.add",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.app.run", "src.math.add", EdgeKind::Calls));
  CHECK(
      has_edge(graph, "src.app.run", "src.factory.Child.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "src.app.localObj", "src.app.localObj.obj.helper",
                 EdgeKind::Calls));

  CHECK(has_edge(graph, "src.factory.Child", "src.factory.Base",
                 EdgeKind::Inherits));
  CHECK(has_edge(graph, "src.factory.Child.run", "src.factory.Base.run",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.factory.hoisted", "src.factory.later",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.factory.localShadow",
                 "src.factory.localShadow.add", EdgeKind::Calls));

  CHECK_FALSE(
      has_edge(graph, "src.factory.shadowed", "src.math.add", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "src.factory.localShadow", "src.math.add",
                       EdgeKind::Calls));

  CHECK(has_edge(graph, "src.factory.fromAlias", "src.math.Calculator",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.factory.fromAlias", "src.math.Calculator.add",
                 EdgeKind::Calls));

  CHECK(has_edge(graph, "src.use_reexport.useAdd", "src.math.add",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.use_default.build", "src.default.Widget",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.use_default.build", "src.default.Widget.draw",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.use_default_fn.callGreet", "src.default_fn.greet",
                 EdgeKind::Calls));

  CHECK_FALSE(has_edge(graph, "src.use_cycle.useMissing", "src.cycle_a.missing",
                       EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "src.use_ambiguous.callDup",
                       "src.ambiguous_a.dup", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "src.use_ambiguous.callDup",
                       "src.ambiguous_b.dup", EdgeKind::Calls));

  CHECK(has_edge(graph, "src.service.Service", "src.service.Worker",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "src.service.Service.start", "src.service.Worker.run",
                 EdgeKind::Calls));

  CHECK(has_edge(graph, "src/barrel.js", "src/math.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "src/barrel.js", "src/factory.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "src/app.js", "src/barrel.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "src/app.js", "src/math.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "src/components/App.jsx", "src/components/Button.jsx",
                 EdgeKind::Imports));

  CHECK(has_edge(graph, "src.components.App.App",
                 "src.components.Button.Button", EdgeKind::References));
  CHECK(has_edge(graph, "src.components.Button.Panel.render",
                 "src.components.Button.Button", EdgeKind::References));
}

TEST_CASE(
    "JavaScript semantics: existing query operations work on JS and JSX") {
  TempRepo repo("queries");
  write_demo_repo(repo);

  Graph graph = build_repo_graph(repo);
  QueryEngine q(graph);

  auto def = q.exec_query(
      QueryRequest{.op = "find_def", .symbol = "src.components.Button.Button"});
  REQUIRE(def["status"] == true);
  REQUIRE(def["results"].size() == 1);
  CHECK(def["results"][0]["file"] == "src/components/Button.jsx");
  CHECK(def["results"][0]["kind"] == "function");

  auto symbols =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^Button$"});
  CHECK(node_names(symbols) ==
        std::set<std::string>{"src.components.Button.Button"});

  auto enclosing = q.exec_query(
      QueryRequest{.op = "find_enclosing_symbol", .symbol = "src/app.js:9"});
  REQUIRE(enclosing["results"]["nodes"].size() == 1);
  CHECK(enclosing["results"]["nodes"][0]["qualified_name"] == "src.app.run");

  auto summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "src/app.js"});
  CHECK(summary["results"]["file"] == "src/app.js");
  CHECK(summary["results"]["symbols"].size() == 3);
  CHECK(summary["results"]["imports"].size() == 2);

  auto imports =
      q.exec_query(QueryRequest{.op = "find_imports", .symbol = "src/app.js"});
  CHECK(node_names(imports) ==
        std::set<std::string>{"src/barrel.js", "src/math.js"});

  auto module_imports =
      q.exec_query(QueryRequest{.op = "find_imports", .symbol = "src.app"});
  CHECK(node_names(module_imports) ==
        std::set<std::string>{"src/barrel.js", "src/math.js"});

  auto module_summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "src.app"});
  CHECK(module_summary["results"]["file"] == "src/app.js");

  auto importers = q.exec_query(
      QueryRequest{.op = "find_importers", .symbol = "src/math.js"});
  auto math_importers = node_names(importers);
  CHECK(math_importers.contains("src/barrel.js"));
  CHECK(math_importers.contains("src/app.js"));
  CHECK(math_importers.contains("src/reexport.js"));
  CHECK(math_importers.contains("src/factory.js"));

  auto callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "src.math.add"});
  CHECK(callers["status"] == true);
  CHECK(node_names(callers) ==
        std::set<std::string>{"src.app.run", "src.app.total",
                              "src.factory.compute", "src.math.Calculator.add",
                              "src.use_reexport.useAdd"});

  auto calc_callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "src.math.Calculator.add"});
  CHECK(node_names(calc_callers) ==
        std::set<std::string>{"src.app.run", "src.factory.fromAlias",
                              "src.factory.make"});

  auto base_callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "src.factory.Base.run"});
  CHECK(node_names(base_callers) ==
        std::set<std::string>{"src.factory.Child.run"});

  auto callees =
      q.exec_query(QueryRequest{.op = "find_callees", .symbol = "src.app.run"});
  CHECK(node_names(callees) ==
        std::set<std::string>{"src.factory.Child", "src.factory.Child.run",
                              "src.factory.compute", "src.math.Calculator",
                              "src.math.Calculator.add", "src.math.add"});

  auto call_graph = q.exec_query(
      QueryRequest{.op = "call_graph", .symbol = "src.app.run", .context = 1});
  CHECK(call_graph["status"] == true);
  CHECK(call_graph["results"]["nodes"].size() == 7);
  CHECK(call_graph["results"]["edges"].size() == 6);

  auto dependents = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "src.math.add", .context = 1});
  CHECK(dependents["status"] == true);
  CHECK(node_names(dependents) ==
        std::set<std::string>{"src.app.run", "src.app.total",
                              "src.factory.compute", "src.math.Calculator.add",
                              "src.math.add", "src.use_reexport.useAdd"});

  auto file_context = q.exec_query(
      QueryRequest{.op = "file_context", .symbol = "src/components/App.jsx"});
  CHECK(file_context["status"] == true);
  CHECK(file_context["results"]["nodes"].size() == 1);
  CHECK(file_context["results"]["nodes"][0]["qualified_name"] ==
        "src.components.App.App");

  auto superclasses = q.exec_query(
      QueryRequest{.op = "find_superclasses", .symbol = "src.factory.Child"});
  CHECK(node_names(superclasses) == std::set<std::string>{"src.factory.Base"});

  auto subclasses = q.exec_query(
      QueryRequest{.op = "find_subclasses", .symbol = "src.factory.Base"});
  CHECK(node_names(subclasses) == std::set<std::string>{"src.factory.Child"});

  auto overrides = q.exec_query(
      QueryRequest{.op = "find_overrides", .symbol = "src.factory.Child.run"});
  CHECK(node_names(overrides) == std::set<std::string>{"src.factory.Base.run"});

  auto refs = q.exec_query(QueryRequest{
      .op = "find_refs", .symbol = "src.components.Button.Button"});
  CHECK(refs["results"].size() == 2);

  auto most_called = q.exec_query(
      QueryRequest{.op = "find_most_called", .symbol = "", .context = 5});
  REQUIRE_FALSE(most_called["results"]["nodes"].empty());
  CHECK(most_called["results"]["nodes"][0]["qualified_name"] == "src.math.add");
  CHECK(most_called["results"]["nodes"][0]["call_count"] == 5);

  auto impact = q.exec_query(QueryRequest{
      .op = "impact_analysis", .symbol = "src.math.add", .context = 2});
  REQUIRE(impact["status"] == true);
  auto direct_names = node_names(impact, "direct_dependents");
  CHECK(direct_names.contains("src.factory.compute"));
  CHECK(direct_names.contains("src.app.total"));
  CHECK(direct_names.contains("src.app.run"));
  CHECK(impact["results"]["summary"]["module_importer_count"] > 0);

  auto context = q.exec_query(QueryRequest{
      .op = "symbol_context", .symbol = "src.math.add", .context = -1});
  CHECK(context["status"] == true);
  CHECK(context["results"]["definitions"].size() == 1);
  CHECK(context["results"]["callers"].size() == 5);

  auto decorated =
      q.exec_query(QueryRequest{.op = "find_decorated", .symbol = "."});
  CHECK(decorated["status"] == true);
  CHECK(decorated["results"]["nodes"].empty());

  auto overloads = q.exec_query(
      QueryRequest{.op = "find_overloads", .symbol = "src.math.add"});
  CHECK(overloads["status"] == true);
  CHECK(overloads["results"]["nodes"].empty());
}

TEST_CASE("JavaScript CommonJS: requires, exports, prototype/object methods "
          "and this") {
  TempRepo repo("cjs-semantics");
  write_commonjs_repo(repo);

  Graph graph = build_repo_graph(repo);

  auto has_node = [&](std::string_view qname) {
    return find_node(graph, qname) != nullptr;
  };

  CHECK(has_node("lib.view.View"));
  CHECK(has_node("lib.view.View.lookup"));
  CHECK(has_node("lib.view.View.resolve"));
  CHECK(has_node("lib.view.View.render"));
  CHECK_FALSE(has_node("lib.view.lookup"));
  CHECK_FALSE(has_node("lib.view.render"));
  REQUIRE(find_node(graph, "lib.view.View.lookup") != nullptr);
  REQUIRE(find_node(graph, "lib.view.View.render") != nullptr);
  CHECK(find_node(graph, "lib.view.View.lookup")->kind == NodeKind::Method);
  CHECK(find_node(graph, "lib.view.View.render")->kind == NodeKind::Method);

  CHECK(has_node("lib.app.app"));
  REQUIRE(find_node(graph, "lib.app.app") != nullptr);
  CHECK(find_node(graph, "lib.app.app")->kind == NodeKind::Variable);
  CHECK(has_node("lib.app.app.render"));
  CHECK(has_node("lib.app.app.enabled"));
  CHECK(has_node("lib.app.app.set"));
  CHECK(has_node("lib.app.app.normalize"));
  CHECK(has_node("lib.app.tryRender"));
  CHECK_FALSE(has_node("lib.app.render"));
  CHECK(has_node("lib.app.app.render.view"));
  CHECK_FALSE(has_node("lib.app.render.view"));

  CHECK(has_node("lib.utils.normalize"));
  CHECK(has_node("lib.format.format"));
  CHECK_FALSE(has_node("lib.utils.format"));
  CHECK_FALSE(has_node("lib.app.View"));
  CHECK_FALSE(has_node("lib.view.normalize"));

  CHECK(has_node("lib.factory.createView"));
  CHECK(has_node("lib.factory.useFactory"));
  CHECK(has_node("lib.objects.make"));
  CHECK(has_node("lib.objects.open"));
  CHECK(has_node("lib.objects.render"));
  CHECK(has_node("lib.objects.create"));
  REQUIRE(find_node(graph, "lib.objects.render") != nullptr);
  REQUIRE(find_node(graph, "lib.objects.create") != nullptr);
  CHECK(find_node(graph, "lib.objects.render")->kind == NodeKind::Method);
  CHECK(find_node(graph, "lib.objects.create")->kind == NodeKind::Method);

  CHECK(has_edge(graph, "lib.view.View", "lib.view.View.lookup",
                 EdgeKind::Contains));
  CHECK(has_edge(graph, "lib.view.View", "lib.view.View.render",
                 EdgeKind::Contains));
  CHECK(
      has_edge(graph, "lib.app.app", "lib.app.app.render", EdgeKind::Contains));
  CHECK(has_edge(graph, "lib.app.app", "lib.app.app.set", EdgeKind::Contains));

  CHECK(has_edge(graph, "lib/utils.js", "lib/format.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/view.js", "lib/utils.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/app.js", "lib/view.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/app.js", "lib/utils.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/factory.js", "lib/view.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/index.js", "lib/app.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/objects.js", "lib/view.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/consumer.js", "lib/index.js", EdgeKind::Imports));
  CHECK(has_edge(graph, "lib/object_consumer.js", "lib/objects.js",
                 EdgeKind::Imports));
  CHECK(has_edge(graph, "index.js", "lib/index.js", EdgeKind::Imports));
  CHECK(
      has_edge(graph, "test/root_consumer.js", "index.js", EdgeKind::Imports));

  CHECK(has_edge(graph, "lib.view.View", "lib.view.View.lookup",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.view.View.lookup", "lib.view.View.resolve",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.view.View.render", "lib.view.View.lookup",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.view.View.resolve", "lib.utils.normalize",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.utils.normalize", "lib.format.format",
                 EdgeKind::Calls));

  CHECK(
      has_edge(graph, "lib.app.app.render", "lib.view.View", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.app.app.render", "lib.app.tryRender",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.app.tryRender", "lib.view.View.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.app.app.enabled", "lib.app.app.set",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.app.app.normalize", "lib.utils.normalize",
                 EdgeKind::Calls));

  CHECK(has_edge(graph, "lib.factory.createView", "lib.view.View",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.factory.useFactory", "lib.view.View.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.consumer.open", "lib.app.app.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.objects.make", "lib.view.View", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.objects.open", "lib.view.View.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.objects.render", "lib.view.View.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.objects.create", "lib.objects.make",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.object_consumer.run", "lib.objects.open",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.object_consumer.render", "lib.objects.render",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "test.root_consumer.open", "lib.app.app.render",
                 EdgeKind::Calls));

  CHECK_FALSE(has_edge(graph, "lib.ambig.callRender", "lib.ambig.A.render",
                       EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "lib.ambig.callRender", "lib.ambig.B.render",
                       EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.ambig.useTargets", "lib.ambig.callRender",
                 EdgeKind::Calls));
  CHECK(
      has_edge(graph, "lib.ambig.useTargets", "lib.ambig.A", EdgeKind::Calls));
  CHECK(
      has_edge(graph, "lib.ambig.useTargets", "lib.ambig.B", EdgeKind::Calls));
}

TEST_CASE("JavaScript inference: static return and field type propagation") {
  TempRepo repo("static-field-flow");
  repo.write("lib/state.js", R"(class CodePathState {
  pushLoopContext(type, label) {
    return type;
  }

  popLoopContext() {
    return 1;
  }
}
module.exports = CodePathState;
)");
  repo.write("lib/code-path.js", R"(const CodePathState = require('./state');
class CodePath {
  constructor() {
    Object.defineProperty(this, "internal", {
      value: new CodePathState(),
    });
  }

  static getState(codePath) {
    return codePath.internal;
  }
}
module.exports = CodePath;
)");
  repo.write("lib/analyzer.js", R"(const CodePath = require('./code-path');

class CodePathAnalyzer {
  constructor() {
    this.codePath = null;
  }

  enterNode(node) {
    processCodePathToEnter(this, node);
    const state = stateFromHelper(this);
    state.pushLoopContext(node.type, node.label);
  }

  leaveNode(node) {
    processCodePathToExit(this, node);
  }
}

function stateFromHelper(analyzer) {
  return CodePath.getState(analyzer.codePath);
}

function processCodePathToEnter(analyzer, node) {
  let codePath = analyzer.codePath;
  let state = codePath && CodePath.getState(codePath);

  function startCodePath() {
    codePath = analyzer.codePath = new CodePath();
    state = CodePath.getState(codePath);
  }

  if (node.start) {
    startCodePath();
  }

  state.pushLoopContext(node.type, node.label);
}

function processCodePathToExit(analyzer, node) {
  const codePath = analyzer.codePath;
  const state = CodePath.getState(codePath);
  state.popLoopContext();
}

function loopA() {
  return loopB();
}

function loopB() {
  return loopA();
}

module.exports = { CodePathAnalyzer };
)");
  repo.write("lib/private-field.js", R"(class Loader {
  load() {
    return 1;
  }
}

class Service {
  #loader;

  constructor() {
    this.#loader = new Loader();
  }

  use() {
    return this.#loader.load();
  }

  reload() {
    const current = this.#loader;
    return current.load();
  }
}

module.exports = { Service };
)");

  Graph graph = build_repo_graph(repo);

  CHECK(has_edge(graph, "lib.analyzer.CodePathAnalyzer.enterNode",
                 "lib.analyzer.processCodePathToEnter", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.analyzer.CodePathAnalyzer.leaveNode",
                 "lib.analyzer.processCodePathToExit", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.analyzer.processCodePathToEnter",
                 "lib.state.CodePathState.pushLoopContext", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.analyzer.processCodePathToExit",
                 "lib.state.CodePathState.popLoopContext", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.analyzer.CodePathAnalyzer.enterNode",
                 "lib.state.CodePathState.pushLoopContext", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.code-path.CodePath.constructor",
                 "lib.state.CodePathState", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.private-field.Service.use",
                 "lib.private-field.Loader.load", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.private-field.Service.reload",
                 "lib.private-field.Loader.load", EdgeKind::Calls));
}

TEST_CASE(
    "JavaScript inference: destructured wrappers and this/super arguments") {
  TempRepo repo("wrapper-arguments");
  repo.write("lib/linter.js", R"(class Linter {
  verifyAndFix(text) {
    return text;
  }
}
module.exports = Linter;
)");
  repo.write("lib/helpers.js", R"(var Linter = require('./linter');

function verifyText({ text, linter }) {
  return linter.verifyAndFix(text);
}

function lintFile(filePath, linter) {
  function readAndVerifyFile() {
    return verifyText({ text: filePath, linter });
  }

  return readAndVerifyFile();
}

function run(linter) {
  return lintFile('a.js', linter);
}

function testCaller() {
  return run(new Linter());
}

class Base {
  handle() {
    return 1;
  }
}

class Child extends Base {
  run() {
    return helperThis(this);
  }

  callBase() {
    return helperSuper(super);
  }
}

function helperThis(target) {
  return target.handle();
}

function helperSuper(target) {
  return target.handle();
}

class A {
  render() {
    return 1;
  }
}

class B {
  render() {
    return 2;
  }
}

function ambiguous({ target }) {
  return target.render();
}

function testAmbiguous() {
  ambiguous({ target: new A() });
  ambiguous({ target: new B() });
}

exports.testCaller = testCaller;
)");

  Graph graph = build_repo_graph(repo);

  CHECK(has_edge(graph, "lib.helpers.testCaller", "lib.helpers.run",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.run", "lib.helpers.lintFile",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.lintFile",
                 "lib.helpers.lintFile.readAndVerifyFile", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.lintFile.readAndVerifyFile",
                 "lib.helpers.verifyText", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.verifyText",
                 "lib.linter.Linter.verifyAndFix", EdgeKind::Calls));

  CHECK(has_edge(graph, "lib.helpers.Child.run", "lib.helpers.helperThis",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.helperThis", "lib.helpers.Base.handle",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.Child.callBase", "lib.helpers.helperSuper",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.helpers.helperSuper", "lib.helpers.Base.handle",
                 EdgeKind::Calls));

  CHECK_FALSE(has_edge(graph, "lib.helpers.ambiguous", "lib.helpers.A.render",
                       EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "lib.helpers.ambiguous", "lib.helpers.B.render",
                       EdgeKind::Calls));
}

TEST_CASE(
    "JavaScript inference: fixed point propagates through wrapper chains") {
  TempRepo repo("inference-fixed-point");
  repo.write("lib/view.js", R"(class View {
  render() {
    return 1;
  }
}
module.exports = View;
)");
  repo.write("lib/chain.js", R"(var View = require('./view');

function renderTarget(value) {
  return value.render();
}

function wrapOne(value) {
  return renderTarget(value);
}

function wrapTwo(value) {
  return wrapOne(value);
}

function wrapThree(value) {
  return wrapTwo(value);
}

function run() {
  return wrapThree(new View());
}

exports.run = run;
)");

  Graph graph = build_repo_graph(repo);

  CHECK(
      has_edge(graph, "lib.chain.run", "lib.chain.wrapThree", EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.chain.wrapThree", "lib.chain.wrapTwo",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.chain.wrapTwo", "lib.chain.wrapOne",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.chain.wrapOne", "lib.chain.renderTarget",
                 EdgeKind::Calls));
  CHECK(has_edge(graph, "lib.chain.renderTarget", "lib.view.View.render",
                 EdgeKind::Calls));
}

TEST_CASE("JavaScript CommonJS: existing query operations and inference") {
  TempRepo repo("cjs-queries");
  write_commonjs_repo(repo);

  Graph graph = build_repo_graph(repo);
  QueryEngine q(graph);

  auto summary =
      q.exec_query(QueryRequest{.op = "file_summary", .symbol = "lib/app.js"});
  CHECK(summary["status"] == true);
  CHECK(summary["results"]["imports"].size() == 2);
  CHECK(summary["results"]["symbols"].size() == 2);
  auto app_symbols = summary["results"]["symbols"];
  bool has_app = false;
  bool has_try_render = false;

  for (const auto &symbol : app_symbols) {
    if (symbol["qualified_name"] == "lib.app.app")
      has_app = true;
    if (symbol["qualified_name"] == "lib.app.tryRender")
      has_try_render = true;
    CHECK(symbol["qualified_name"] != "lib.app.render");
  }

  CHECK(has_app);
  CHECK(has_try_render);

  auto utils_summary = q.exec_query(
      QueryRequest{.op = "file_summary", .symbol = "lib/utils.js"});
  REQUIRE(utils_summary["results"]["symbols"].size() == 1);
  CHECK(utils_summary["results"]["symbols"][0]["qualified_name"] ==
        "lib.utils.normalize");
  CHECK(utils_summary["results"]["symbols"][0]["kind"] == "function");

  auto view_symbols =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^View$"});
  CHECK(node_names(view_symbols) == std::set<std::string>{"lib.view.View"});

  auto format_symbols =
      q.exec_query(QueryRequest{.op = "find_symbols", .symbol = "^format$"});
  CHECK(node_names(format_symbols) ==
        std::set<std::string>{"lib.format.format"});

  auto def = q.exec_query(
      QueryRequest{.op = "find_def", .symbol = "lib.view.View.render"});
  REQUIRE(def["results"].size() == 1);
  CHECK(def["results"][0]["kind"] == "method");

  auto render_callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "lib.view.View.render"});
  CHECK(node_names(render_callers) ==
        std::set<std::string>{"lib.app.tryRender", "lib.factory.useFactory",
                              "lib.objects.open", "lib.objects.render"});

  auto view_callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "lib.view.View"});
  CHECK(node_names(view_callers) ==
        std::set<std::string>{"lib.app.app.render", "lib.factory.createView",
                              "lib.objects.make"});

  auto app_render_callers = q.exec_query(
      QueryRequest{.op = "find_callers", .symbol = "lib.app.app.render"});
  CHECK(node_names(app_render_callers) ==
        std::set<std::string>{"lib.consumer.open", "test.root_consumer.open"});

  auto view_importers = q.exec_query(
      QueryRequest{.op = "find_importers", .symbol = "lib/view.js"});
  CHECK(node_names(view_importers) == std::set<std::string>{"lib/app.js",
                                                            "lib/factory.js",
                                                            "lib/objects.js"});

  auto index_imports = q.exec_query(
      QueryRequest{.op = "find_imports", .symbol = "lib/index.js"});
  CHECK(node_names(index_imports) == std::set<std::string>{"lib/app.js"});

  auto refs = q.exec_query(
      QueryRequest{.op = "find_refs", .symbol = "lib.view.View.lookup"});
  CHECK(refs["results"].size() == 1);

  auto dependents = q.exec_query(QueryRequest{
      .op = "find_dependents", .symbol = "lib.view.View.render", .context = 2});
  auto dependent_names = node_names(dependents);
  CHECK(dependent_names.contains("lib.app.tryRender"));
  CHECK(dependent_names.contains("lib.app.app.render"));
  CHECK(dependent_names.contains("lib.factory.useFactory"));
  CHECK(dependent_names.contains("lib.objects.open"));

  auto impact = q.exec_query(QueryRequest{
      .op = "impact_analysis", .symbol = "lib.view.View.render", .context = 3});
  REQUIRE(impact["status"] == true);
  auto direct_names = node_names(impact, "direct_dependents");
  CHECK(direct_names.contains("lib.app.tryRender"));
  CHECK(direct_names.contains("lib.factory.useFactory"));
  CHECK(direct_names.contains("lib.objects.open"));
  CHECK(direct_names.contains("lib.objects.render"));
  auto transitive_names = node_names(impact, "transitive_dependents");
  CHECK(transitive_names.contains("lib.app.app.render"));
  CHECK(impact["results"]["summary"]["module_importer_count"] > 0);

  auto context = q.exec_query(QueryRequest{
      .op = "symbol_context", .symbol = "lib.view.View.render", .context = -1});
  CHECK(context["status"] == true);
  CHECK(context["results"]["callers"].size() == 4);

  auto file_context =
      q.exec_query(QueryRequest{.op = "file_context", .symbol = "lib/app.js"});
  bool found_app_method = false;

  for (const auto &node : file_context["results"]["nodes"]) {
    CHECK(node["qualified_name"] != "lib.app.render");

    if (node["qualified_name"] == "lib.app.app.render")
      found_app_method = true;
  }

  CHECK(found_app_method);
}

TEST_CASE(
    "JavaScript incremental reindex refreshes semantic calls and exports") {
  TempRepo repo("incremental");
  repo.write("a.js", R"(export function target() {
  return 1;
}
)");
  repo.write("b.js", R"(import { target } from "./a";

export function caller() {
  return target();
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  REQUIRE(commit_snapshot(opts, update.graph, update.result).status ==
          BuildStatus::Built);

  {
    auto graph = snapshot_load(
        opts.qdcg_dir /
        Manifest(opts.qdcg_dir / "manifest.json").snapshots.front());
    CHECK(has_edge(graph, "b.caller", "a.target", EdgeKind::Calls));
  }

  repo.write("b.js", R"(import { target } from "./a";

export function caller() {
  return target() + target();
}
)");

  auto incremental = build_incremental(opts);
  REQUIRE(incremental.result.status == BuildStatus::Reindexed);
  CHECK(has_edge(incremental.graph, "b.caller", "a.target", EdgeKind::Calls));

  std::uint64_t call_sites = 0;

  for (const Edge &edge : incremental.graph.edges) {
    const Node *src = incremental.graph.node(edge.src);
    const Node *dst = incremental.graph.node(edge.dst);

    if (src && dst && src->qualified_name == "b.caller" &&
        dst->qualified_name == "a.target" && edge.kind == EdgeKind::Calls)
      ++call_sites;
  }

  CHECK(call_sites == 2);

  repo.write("a.js", R"(export function renamed() {
  return 1;
}
)");

  auto renamed = build_incremental(opts);
  REQUIRE(renamed.result.status == BuildStatus::Reindexed);
  CHECK(find_node(renamed.graph, "a.renamed") != nullptr);
  CHECK(find_node(renamed.graph, "a.target") == nullptr);
  CHECK_FALSE(
      has_edge(renamed.graph, "b.caller", "a.renamed", EdgeKind::Calls));
}

TEST_CASE(
    "JavaScript incremental reindex refreshes CommonJS calls and exports") {
  TempRepo repo("cjs-incremental");
  repo.write("a.js", R"(exports.target = function () {
  return 1;
};
)");
  repo.write("b.js", R"(var { target } = require('./a');

exports.caller = function () {
  return target();
};
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  REQUIRE(commit_snapshot(opts, update.graph, update.result).status ==
          BuildStatus::Built);
  CHECK(has_edge(update.graph, "b.caller", "a.target", EdgeKind::Calls));

  repo.write("b.js", R"(var { target } = require('./a');

exports.caller = function () {
  return target() + target();
};
)");

  auto incremental = build_incremental(opts);
  REQUIRE(incremental.result.status == BuildStatus::Reindexed);

  std::uint64_t call_sites = 0;

  for (const Edge &edge : incremental.graph.edges) {
    const Node *src = incremental.graph.node(edge.src);
    const Node *dst = incremental.graph.node(edge.dst);

    if (src && dst && src->qualified_name == "b.caller" &&
        dst->qualified_name == "a.target" && edge.kind == EdgeKind::Calls)
      ++call_sites;
  }

  CHECK(call_sites == 2);

  repo.write("a.js", R"(exports.renamed = function () {
  return 1;
};
)");

  auto renamed = build_incremental(opts);
  REQUIRE(renamed.result.status == BuildStatus::Reindexed);
  CHECK(find_node(renamed.graph, "a.renamed") != nullptr);
  CHECK(find_node(renamed.graph, "a.target") == nullptr);
  CHECK_FALSE(
      has_edge(renamed.graph, "b.caller", "a.renamed", EdgeKind::Calls));
}

TEST_CASE(
    "JavaScript chained call receivers resolve through intermediate calls") {
  TempRepo repo("chained-calls");
  repo.write("chain.js", R"(class Inner {
  hit() {}
}
class Builder {
  build() { return new Inner(); }
  static create() { return new Builder(); }
}
function getBuilder() { return Builder.create(); }
function chainedReturn() { return getBuilder().build(); }
function run() {
  chainedReturn().hit();
  const x = getBuilder().build();
  x.hit();
  function takes(v) { v.hit(); }
  takes(getBuilder().build());
}
class Holder {
  constructor() { this.inner = getBuilder().build(); }
  go() { this.inner.hit(); }
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  CHECK(has_edge(g, "chain.run", "chain.Inner.hit", EdgeKind::Calls));
  CHECK(has_edge(g, "chain.run.takes", "chain.Inner.hit", EdgeKind::Calls));
  CHECK(has_edge(g, "chain.Holder.go", "chain.Inner.hit", EdgeKind::Calls));
}

TEST_CASE("JavaScript container and element inference covers common flows") {
  TempRepo repo("containers");
  repo.write("containers.js", R"(class Item {
  render() {}
}
function arrays() {
  const items = [new Item()];
  items[0].render();
  for (const item of items) item.render();
  const [first, ...rest] = items;
  first.render();
  rest[0].render();
  const copy = [...items];
  copy[0].render();
  const built = [];
  built.push(new Item());
  built[0].render();
}
function objects() {
  const cfg = { item: new Item() };
  cfg.item.render();
  const { item: picked } = cfg;
  picked.render();
  const copy = { ...cfg };
  copy.item.render();
}
function maps() {
  const map = new Map([['a', new Item()]]);
  map.get('a').render();
  const got = map.get('a');
  got.render();
  for (const [k, v] of map) v.render();
  const built = new Map();
  built.set('x', new Item());
  built.get('x').render();
  const set = new Set([new Item()]);
  for (const v of set) v.render();
}
function paramArray(items) {
  items[0].render();
  for (const item of items) item.render();
}
function callParamArray() { paramArray([new Item()]); }
function paramObject({ items }) {
  for (const item of items) item.render();
}
function callParamObject() { paramObject({ items: [new Item()] }); }
function restParam(...items) {
  items[0].render();
}
function callRest() { restParam(new Item(), new Item()); }
function spreadCall(items) {
  paramArray(...items);
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  for (std::string_view caller :
       {"containers.arrays", "containers.objects", "containers.maps",
        "containers.paramArray", "containers.paramObject",
        "containers.restParam"}) {
    CHECK(has_edge(g, caller, "containers.Item.render", EdgeKind::Calls));
  }
}

TEST_CASE("JavaScript cross-file parameter propagation is order independent") {
  TempRepo repo("cross-file-params");
  repo.write("a_callee.js", R"(export class Item {
  render() {}
}
export function use(item) {
  item.render();
}
export function pass(item) {
  use(item);
}
)");
  repo.write("z_caller.js", R"(import { Item, pass } from './a_callee.js';
export function run() {
  pass(new Item());
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  CHECK(has_edge(g, "z_caller.run", "a_callee.pass", EdgeKind::Calls));
  CHECK(has_edge(g, "a_callee.pass", "a_callee.use", EdgeKind::Calls));
  CHECK(has_edge(g, "a_callee.use", "a_callee.Item.render", EdgeKind::Calls));
}

TEST_CASE("JavaScript decorators and static syntax edge cases") {
  TempRepo repo("decorators-static");
  repo.write("other.js", R"(export class Tool {
  run() {}
}
export function make() {
  return new Tool();
}
)");
  repo.write("main.js", R"(import { Tool, make } from './other.js';
export * as api from './other.js';

@classDec({ a: 1 })
class Decorated {
  @methodDec
  ['computed']() {}
  @fieldDec
  value = 1;
}

class StaticBlock {
  static { helper(); }
}
function helper() {}

function useStatic() {
  helper();
  const d = new Decorated();
  d['computed']();
}
)");
  repo.write("reexport.js", R"(import { api } from './main.js';
export function useNamespace() {
  api.make().run();
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  const Node *cls = find_node(g, "main.Decorated");
  REQUIRE(cls != nullptr);
  REQUIRE(cls->decorators.size() == 1);
  CHECK(cls->decorators[0].name == "classDec");
  CHECK(cls->decorators[0].args == "{ a: 1 }");

  const Node *method = find_node(g, "main.Decorated.computed");
  REQUIRE(method != nullptr);
  REQUIRE(method->decorators.size() == 1);
  CHECK(method->decorators[0].name == "methodDec");

  const Node *field = find_node(g, "main.Decorated.value");
  REQUIRE(field != nullptr);
  REQUIRE(field->decorators.size() == 1);
  CHECK(field->decorators[0].name == "fieldDec");

  QueryEngine q(g);
  auto decorated = q.exec_query(QueryRequest{
      .op = "find_decorated", .symbol = "^(classDec|methodDec|fieldDec)$"});
  CHECK(decorated["results"]["nodes"].size() == 3);

  CHECK(has_edge(g, "main.StaticBlock", "main.helper", EdgeKind::Calls));
  CHECK(has_edge(g, "main.useStatic", "main.Decorated.computed",
                 EdgeKind::Calls));
  CHECK(has_edge(g, "main.useStatic", "main.helper", EdgeKind::Calls));
  CHECK(
      has_edge(g, "reexport.useNamespace", "other.Tool.run", EdgeKind::Calls));
}

TEST_CASE("JavaScript block scoping, reassignment and hoisting") {
  TempRepo repo("scope");
  repo.write("scope.js", R"(class A {
  run() {}
}
class B {
  run() {}
}
function shadow() {
  const x = new A();
  {
    const x = new B();
    x.run();
  }
  x.run();
}
function reassign() {
  let y = new A();
  y = new B();
  y.run();
}
function varShadow() {
  const z = new A();
  if (true) {
    var z = new B();
  }
  z.run();
}
function hoisted() {
  target();
  function target() {}
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  CHECK(has_edge(g, "scope.shadow", "scope.A.run", EdgeKind::Calls));
  CHECK(has_edge(g, "scope.shadow", "scope.B.run", EdgeKind::Calls));
  CHECK(has_edge(g, "scope.reassign", "scope.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(g, "scope.reassign", "scope.A.run", EdgeKind::Calls));
  CHECK(has_edge(g, "scope.varShadow", "scope.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(g, "scope.varShadow", "scope.A.run", EdgeKind::Calls));
  CHECK(has_edge(g, "scope.hoisted", "scope.hoisted.target", EdgeKind::Calls));
}

TEST_CASE("JavaScript resolves path aliases, package imports and packages") {
  TempRepo repo("modules");
  repo.write("package.json", R"({
  "name": "rootapp",
  "workspaces": ["packages/*"],
  "imports": {
    "#util": "./src/lib/util.js"
  }
})");
  repo.write("tsconfig.json", R"({
  // alias configuration
  "compilerOptions": {
    "baseUrl": ".",
    "paths": {
      "@/*": ["src/*"]
    }
  }
})");
  repo.write("src/lib/util.js", R"(export class Helper {
  help() {}
}
export function makeHelper() { return new Helper(); }
)");
  repo.write("packages/mylib/package.json", R"({
  "name": "mylib",
  "exports": {
    ".": "./src/index.js",
    "./utils": "./src/utils.js"
  }
})");
  repo.write("packages/mylib/src/index.js",
             R"(export function packageMain(x) { x.help(); }
)");
  repo.write("packages/mylib/src/utils.js", R"(export class Tool {
  run() {}
}
export function makeTool() { return new Tool(); }
)");
  repo.write("node_modules/pkg/package.json", R"({
  "name": "pkg",
  "exports": {
    ".": "./dist/index.js",
    "./feature": "./dist/feature.js"
  }
})");
  repo.write("node_modules/pkg/dist/index.js", R"(export class Pkg {
  go() {}
}
)");
  repo.write("node_modules/pkg/dist/feature.js", R"(export class Remote {
  act() {}
}
export function makeRemote() { return new Remote(); }
)");
  repo.write("app.js", R"(import { makeHelper } from '@/lib/util';
import { makeTool } from 'mylib/utils';
import { packageMain } from 'mylib';
import { Helper, makeHelper as mh } from '#util';
import { Pkg } from 'pkg';
import { makeRemote } from 'pkg/feature';

export function run() {
  makeHelper().help();
  makeTool().run();
  packageMain(makeHelper());
  mh().help();
  new Pkg().go();
  makeRemote().act();
}
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  const Graph &g = update.graph;

  CHECK(has_edge(g, "app.run", "src.lib.util.Helper.help", EdgeKind::Calls));
  CHECK(has_edge(g, "app.run", "packages.mylib.src.utils.Tool.run",
                 EdgeKind::Calls));
  CHECK(has_edge(g, "packages.mylib.src.index.packageMain",
                 "src.lib.util.Helper.help", EdgeKind::Calls));
  CHECK(has_edge(g, "app.run", "node_modules.pkg.dist.index.Pkg.go",
                 EdgeKind::Calls));
  CHECK(has_edge(g, "app.run", "node_modules.pkg.dist.feature.Remote.act",
                 EdgeKind::Calls));
  CHECK(has_edge(g, "app.js", "src/lib/util.js", EdgeKind::Imports));
  CHECK(
      has_edge(g, "app.js", "packages/mylib/src/utils.js", EdgeKind::Imports));
  CHECK(has_edge(g, "app.js", "node_modules/pkg/dist/index.js",
                 EdgeKind::Imports));
}

TEST_CASE("JavaScript scopes: parameters shadow outer bindings and blocks") {
  TempRepo repo("scopes-shadow");
  repo.write("app.js", R"(class A { run() {} }
class B { run() {} }
const x = new A();
function useParam(x) { x.run(); }
function callParam() { useParam(new B()); }
function oneLine() { const y = new A(); { const y = new B(); y.run(); } y.run(); }
function caught() { const e = new A(); try { throw 1; } catch (e) { e.run(); } }
)");

  Graph graph = build_repo_graph(repo);

  CHECK(has_edge(graph, "app.useParam", "app.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.useParam", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.oneLine", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.oneLine", "app.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.caught", "app.A.run", EdgeKind::Calls));
}

TEST_CASE("JavaScript containers: literal destructuring and ambiguity") {
  TempRepo repo("containers-destruct");
  repo.write("app.js", R"(class A { run() {} }
class B { run() {} }
function obj() {
  const { x } = { x: new A() };
  x.run();
}
function arr() {
  const [a] = [new A()];
  a.run();
}
function het() {
  const [a, b] = [new A(), new B()];
  b.run();
}
function hetIndex() {
  const arr = [new A(), new B()];
  arr[1].run();
}
)");

  Graph graph = build_repo_graph(repo);

  CHECK(has_edge(graph, "app.obj", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.arr", "app.A.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.het", "app.A.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.het", "app.B.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.hetIndex", "app.A.run", EdgeKind::Calls));
  CHECK_FALSE(has_edge(graph, "app.hetIndex", "app.B.run", EdgeKind::Calls));
}

TEST_CASE("JavaScript arrow returns, object chains and lexical this") {
  TempRepo repo("arrows-chains");
  repo.write("app.js", R"(class A { run() {} }
const make = () => new A();
const obj = {
  go: () => new A(),
  method() { return new A(); }
};
function direct() { make().run(); }
function objGo() { obj.go().run(); }
function objMethod() { obj.method().run(); }
function named() {
  const f = function fact(n) { if (n) fact(n - 1); };
  f(2);
}
class C {
  method() {
    const inner = () => this.helper();
    inner();
  }
  helper() {}
}
function useC() { new C().method(); }
)");

  Graph graph = build_repo_graph(repo);

  CHECK(has_edge(graph, "app.direct", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.objGo", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.objMethod", "app.A.run", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.named.f", "app.named.f", EdgeKind::Calls));
  CHECK(has_edge(graph, "app.C.method.inner", "app.C.helper", EdgeKind::Calls));
}

TEST_CASE("JavaScript incremental cross-file inference matches fresh build") {
  TempRepo repo("incremental-inference");
  repo.write("lib.js", R"(export class A { run() {} }
export class B { run() {} }
)");
  repo.write("target.js", R"(export function use(x) { x.run(); }
)");
  repo.write("caller.js", R"(import { A } from './lib.js';
import { use } from './target.js';
export function callIt() { use(new A()); }
)");

  IndexOptions opts{repo.path, repo.path / ".qdcg", ""};
  auto update = build_full(opts);
  REQUIRE(update.result.status == BuildStatus::Built);
  REQUIRE(commit_snapshot(opts, update.graph, update.result).status ==
          BuildStatus::Built);
  CHECK(has_edge(update.graph, "target.use", "lib.A.run", EdgeKind::Calls));

  repo.write("caller.js", R"(import { B } from './lib.js';
import { use } from './target.js';
export function callIt() { use(new B()); }
)");

  auto incremental = build_incremental(opts);
  REQUIRE(incremental.result.status == BuildStatus::Reindexed);
  CHECK_FALSE(
      has_edge(incremental.graph, "target.use", "lib.A.run", EdgeKind::Calls));
  CHECK(
      has_edge(incremental.graph, "target.use", "lib.B.run", EdgeKind::Calls));
}
