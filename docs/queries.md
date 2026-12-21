# Query Reference

Run queries with:

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT] [--filter EXPR]
```

Use the following command to list all query operations from the CLI:

```bash
qdcg --list-queries
```

All query operations are read-only and use the snapshot currently loaded by the project worker. Run `qdcg index --repo PATH` before the first query if no snapshot exists and after source changes; query execution does not reindex. `-c` / `--context` affects snippet-bearing queries, the traversal depth of `call_graph` / `find_dependents` / `impact_analysis`, and the top-N limit of `find_most_called`; it is ignored by other operations.

Symbol-returning query results include:

- `file`, `name`, `line`, `end_line`, and `qualified_name` (definition/file-context/file-summary results also retain `start_line`)
- `kind`, and `visibility`: `unknown`, `public`, `protected`, `private`, `package_private`, or `internal`
- `modifiers`: an array of active modifiers such as `static`, `async`, `abstract`, `override`, or `overload`
- `decorators`: an array of `{name, args, line}` objects in declaration order, such as `{"name": "app.get", "args": "\"/\"", "line": 12}`. Omitted by `find_imports` and `find_importers` (file nodes).

Qualified names use repo-relative directory paths (for example `src.requests.api.request`); unambiguous path suffixes such as `requests.api.request` also resolve. Python semantic imports apply the same unique source-root fallback (`from requests.models import ...` resolves to `src.requests.models`), while ambiguous multi-root matches remain unresolved. JavaScript/JSX module names use the repo-relative path without extension with `/` replaced by `.` (`src/components/Button.jsx` defines `src.components.Button.Button`). File/module queries accept both file paths and module names for Python and JavaScript/JSX.

Language notes:

- **Python**: classes, functions, methods, variables, parameters, decorators, overloads, inheritance, lexical/import resolution, and conservative receiver inference covering annotations, keyword/positional wrapper propagation, `self`/`cls` fields and annotated attributes, explicit `self`/`super()` arguments, and inferred returns from fields/calls (including memoized cross-file target-file facts). Parameters shadow enclosing variable bindings, and chained assignments (`a = b = X`) bind every target.
- **JavaScript/JSX**: classes, functions, arrow/function expressions, class/object methods, variables, parameters, calls (direct, method, constructor, `this`/`super`, prototype/object/constructor methods, simple receiver bindings and local reassignments), ESM imports/exports and CommonJS imports/exports, default/named/namespace imports, `require` default/member/destructured bindings, `module.exports` / `exports.*` defaults, named/alias exports and re-export chains, local re-exports and barrels (`export ... from`, `export * from`, `export * as namespace`) with cycle/ambiguity safeguards, class `extends` inheritance, and JSX component references recorded as `references` edges (intrinsic lowercase tags ignored). Import resolution covers relative files (`.js`/`.jsx`, extensionless paths, `index` files), `tsconfig.json`/`jsconfig.json` `baseUrl`/`paths` aliases, package.json `imports` (`#...`), workspace/self packages, and indexed bare/`node_modules` packages via package `exports` (conditions/subpaths/wildcards), `module`/`main`, and extension/index fallbacks. Assignment-defined methods such as `View.prototype.render = function ...`, `app.render = function ...`, and exported anonymous functions are owned by their prototype/object/module with correct qualified names and `Contains` edges. Conservative parameter inference from direct call arguments (including object-literal properties into destructured parameters, rest/spread arguments, and container literals/expressions for arrays, objects, `Map`, and `Set`) is iterated to a fixed point through wrapper and closure calls, and receiver types flow through simple constructors, local bindings, chained call receivers (`foo().bar()`, `a.b().c()`, object-method chains), indexing/subscripts, loops, destructuring/rest (including literal `{...}`/`[...]` right-hand sides; heterogeneous array/set elements are refused), concise arrow returns, `this`/field chains (including `#private` fields, `Object.defineProperty` value fields, and field containers with `push`/`add`/`set`), static/class methods, and helper return calls. Cross-file parameter types/containers are shared across files; byte-range block scoping (`let`/`const`), function-scoped `var`, `catch` parameters, latest reassignment, hoisted functions, named function-expression self-references, lexical `this`/`super` in arrows, and parameter-over-binding precedence are respected. `static`/`async` modifiers, `private` visibility for `#private` names, and class/method/field decorators (`name`, raw `args`, line) are recorded.
- Unsupported JavaScript/JSX forms remain unresolved rather than guessed: dynamic `import()`/computed `require`, runtime computed method assignments (`app[method] = ...`; static computed/string keys are supported), anonymous default exports/classes (`export default function () {}`, `module.exports = function () {}`), optional chaining edge cases, overloads (JS has none), complex dynamic receivers/mixins/prototype mutation/`eval`, cyclic/fully dynamic cross-file flows, and TypeScript (`.ts`/`.tsx`). JSX is supported through the same `Lang::JavaScript` language/extractor as `.js`.

## `find_def`

Find a definition by exact qualified name, then fall back to fuzzy name matching.

```bash
qdcg query find_def pkg.module.function -c 2
```

Returns definitions with file, name, line/start line, end line, node kind, qualified name, visibility, modifiers, decorators, and an optional snippet controlled by `--context` (`-1` disables snippets, `0` uses the stored definition snippet, positive values add surrounding lines).

## `find_symbols`

Search symbols by name regular expression.

```bash
qdcg query find_symbols '^parse'
qdcg query find_symbols 'pkg\\.module\\.Handler.*'
```

Returns all matching non-file symbol nodes as `nodes`, including file, definition line, name, qualified name, kind, visibility, modifiers, and decorators. Matching is performed against the symbol name only, using case-sensitive ECMAScript regex syntax. Results are sorted by file, line, and qualified name. Invalid regexes return an error response.

## `find_decorated`

Find non-file symbols with a decorator whose name matches a regular expression.

```bash
qdcg query find_decorated '^app\.(get|post)$'
qdcg query find_decorated '^(pytest\.fixture|staticmethod)$'
```

Matching is case-sensitive ECMAScript regex against decorator names without `@` (Python and JavaScript class/method/field decorators are extracted). Returns `nodes` sorted by file, line, and qualified name, including file, definition line, name, qualified name, kind, visibility, modifiers, and all decorators in declaration order. Invalid regexes return an error response.

## `find_most_called`

Rank symbols by incoming `Calls` edges.

```bash
qdcg query find_most_called "" -c 10
qdcg query find_most_called pkg.module -c 5
qdcg query find_most_called ./src/requests -c 5
```

`symbol` scopes target definitions: `""`, `"*"`, or `"."` for all files; otherwise a file path, Python or JavaScript/JSX module name, or directory path (all indexed files beneath it). Unresolved scopes return `nodes: []`.

`context` is top N: `0` defaults to `10`, positive sets the limit, and negative returns an error.

Returns nodes sorted by call count with file, line, name, qualified name, kind, visibility, modifiers, `call_count` (incoming call sites), and `caller_count` (distinct callers). Direct self-recursion is ignored; mutual recursion counts normally. File targets and external/unresolved calls are excluded; counts are per node ID.

## `find_refs`

Find incoming references, calls, imports, and inheritance edges for a symbol.

```bash
qdcg query find_refs pkg.module.function
qdcg query find_refs pkg.module.function \
  --filter '[].{file,references: [references[].{line,kind,snippet}]}'
```

Returns semantic references grouped by file. Each reference includes the exact edge-location line, edge kind, and optional snippet; structural `contains`/`defines` edges are excluded. JavaScript JSX component usages appear as `references` edges. `--context -1` disables snippets; `context == 0` uses the stored edge snippet when available; positive context reads the file; old snapshots without edge locations fall back to the source node start line.

## `find_callers`

Find functions that directly call a symbol.

```bash
qdcg query find_callers pkg.module.function
```

Returns direct callers as `nodes`, with file, definition line, name, qualified name, kind, and `call_sites` containing exact `{line, column}` call locations.

## `find_callees`

Find functions directly called by a symbol.

```bash
qdcg query find_callees pkg.module.function
```

Returns direct callees as `nodes`, with file, definition line, name, qualified name, kind, and `call_sites` containing exact `{line, column}` call locations.

## `find_importers`

Find files that directly import a file or module.

```bash
qdcg query find_importers pkg.module
qdcg query find_importers ./path/to/file
```

Accepts file paths and Python or JavaScript/JSX module names. Returns importing files as `nodes`, with file, name, qualified name, kind, visibility, modifiers, and `import_lines` containing the import statement line numbers.

Only imports that resolve to indexed repository files are represented. JS/JSX imports resolve relative ESM and CommonJS paths, path aliases (`tsconfig.json`/`jsconfig.json`), package.json `imports`, workspace/self packages, and indexed `node_modules`/bare packages via package `exports`/`module`/`main`, plus `export ... from` / `module.exports = require(...)` re-export sources. External packages whose files are not indexed are omitted.

## `find_imports`

Find files directly imported by a file or module.

```bash
qdcg query find_imports pkg.module
qdcg query find_imports ./path/to/file
```

Accepts file paths and Python or JavaScript/JSX module names. Returns imported files as `nodes`, with file, name, qualified name, kind, visibility, modifiers, and `import_lines` containing the import statement line numbers in the source file.

Only imports that resolve to indexed repository files are represented. JS/JSX imports resolve relative ESM and CommonJS paths, path aliases (`tsconfig.json`/`jsconfig.json`), package.json `imports`, workspace/self packages, and indexed `node_modules`/bare packages via package `exports`/`module`/`main`, plus `export ... from` / `module.exports = require(...)` re-export sources. External packages whose files are not indexed are omitted.

## `find_superclasses`

Find the direct superclasses of a class.

```bash
qdcg query find_superclasses pkg.module.ClassName
```

Returns direct superclasses as `nodes`, with file, definition line, name, qualified name, kind, and `base_lines` containing the base-class expression line numbers. Only direct inheritance edges are returned.

## `find_subclasses`

Find the direct subclasses of a class.

```bash
qdcg query find_subclasses pkg.module.ClassName
```

Returns direct subclasses as `nodes`, with file, definition line, name, qualified name, kind, and `base_lines` containing the base-class expression line numbers in each subclass. Only direct inheritance edges are returned.

## `find_overloads`

Find overload declarations and the implementation for a function or method.

```bash
qdcg query find_overloads pkg.module.function
qdcg query find_overloads pkg.module.ClassName.method
```

Returns a `nodes` list containing all definitions in the same file and qualified name when the group contains at least one `overload` modifier. Each node includes `role`: `overload` or `implementation`. JavaScript has no overload declarations, so JS queries return an empty list.

## `find_overrides`

Find ancestor methods overridden by a method, traversing the class inheritance chain transitively.

```bash
qdcg query find_overrides pkg.module.ClassName.method
```

Returns deduplicated method nodes from ancestor classes with the same method name. Works for Python multiple inheritance and JavaScript class `extends`. Each node includes file, definition line, name, qualified name, kind, visibility, and modifiers.

## `call_graph`

Traverse outgoing `Calls` edges from a symbol using breadth-first search.

```bash
qdcg query call_graph pkg.module.function -c 3
```

The default depth is `3` when `--context 0` is used. A positive context value sets the traversal depth. Returns `nodes` and `edges`; nodes expose both `name` and `qualified_name`, and edges include the exact call-site `line` and `column`.

## `find_dependents`

Traverse incoming dependency edges (`Calls`, `References`, `Inherits`, `Imports`) to find symbols, files, or modules affected by a change.

```bash
qdcg query find_dependents pkg.module.function -c 2
qdcg query find_dependents pkg/module.py -c 2
```

The target may be a symbol, file path, or Python/JavaScript/JSX module name. `context` is the maximum traversal depth: `0` defaults to `3`, positive values set the depth, and negative values return an error.

Returns `nodes` and `edges`. Nodes include `id`, file, definition line, name, qualified name, kind, visibility, modifiers, decorators, and `depth` (`0` for the target, increasing outward). Edges preserve the original dependency direction (`src` is the dependent, `dst` is the dependency) with edge `kind`, `line`, and `column`. Structural `Contains`/`Defines` edges and direct self-edges are excluded; cycles are handled with a visited set. Only resolved internal dependency edges are represented.

## `impact_analysis`

Summarize direct and transitive impact of changing a symbol, file, or module.

```bash
qdcg query impact_analysis pkg.module.function -c 2
qdcg query impact_analysis pkg/module.py -c 2
```

Built on `find_dependents`: `context` is max depth (`0` defaults to `3`; negative returns an error). Returns:

- `symbol`, `depth`
- `targets`: depth-0 seed nodes (`file`, `line`, `end_line`, `name`, `qualified_name`, `kind`)
- `direct_dependents` / `transitive_dependents`: each includes `depth` and `relations`: `[{kind, line, column, to}]`, where `to` is the dependency's qualified name
- `affected_files`: `[{file, count, max_depth, kinds}]` aggregated from dependent files only (`count` is the number of dependent nodes in that file, not the number of edges)
- `module_importers`: `[{file, depth}]`, file-level reverse `Imports` traversal from the target definition file(s) up to the same depth limit (labeled separately because it is module-level, not symbol-level, impact)
- `summary`: `{direct_count, transitive_count, file_count, module_importer_count, edge_kinds}`

The same static dependency semantics and limitations as `find_dependents` apply. `module_importers` surfaces package-level consumers even when public re-export aliases are not resolved as symbol calls. Use `--filter` to keep large reports compact, e.g. `--filter '{direct_dependents,affected_files,module_importers,summary}'`.

## `file_context`

List extracted non-file nodes in an exact file path, sorted by start line.

```bash
qdcg query file_context path/to/file.py
```

Returns `nodes` with file, line/start line, end line, name, qualified name, kind, visibility, modifiers, and decorators.

## `find_enclosing_symbol`

Find the innermost class, function, or method containing a file line.

```bash
qdcg query find_enclosing_symbol path/to/file.py:42 -c 2
```

The symbol argument must use the form `<path>:<line>`. Paths are normalized before matching against indexed files. Returns `nodes` containing zero or one node with file, line, start line, end line, name, qualified name, kind, visibility, modifiers, decorators, and an optional snippet controlled by `--context`. Variables, parameters, and file nodes are ignored. Invalid locations return an error response.

## `file_summary`

Return a compact outline of a file's resolved internal imports and top-level symbols.

```bash
qdcg query file_summary path/to/file.py
qdcg query file_summary pkg.module
```

Accepts a file path or Python/JavaScript/JSX module name. Returns `file`, `name`, `line_count`, `imports` (`file` plus `import_lines`), and top-level `symbols` with file, line range, name, qualified name, kind, visibility, modifiers, and decorators. Nested classes, methods, parameters, and local variables are excluded using the graph's `Contains` ownership edges. External/unresolved imports are omitted. Unknown files return an empty summary, and `--context` is ignored.

## `symbol_context`

Return a compact context bundle for a symbol.

```bash
qdcg query symbol_context pkg.module.function -c 2
```

Returns:

- `symbol`: queried symbol
- `definitions`: `find_def` results, including snippets controlled by `--context`
- `references`: incoming semantic edges from `find_refs`
- `callers` / `callees`: direct call neighbors with call sites
- `imports` / `importers`: file-level import relationships for the definition's file
- `superclasses` / `subclasses`: direct class hierarchy neighbors
- `overrides`: ancestor methods overridden by the target
- `overloads`: overload declarations and implementation for the target

All list sections are arrays. `--context -1` disables snippets; `0` uses stored snippets; positive values expand snippets from source.

## Output envelope

`qdcg` returns JSON. Query results are under `results`; errors use:

```json
{
  "status": false,
  "error": "operation not found"
}
```
