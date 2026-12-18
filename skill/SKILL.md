---
name: qdcg
description: Query Python repositories structurally with the qdcg CLI for definitions, references, call graphs, imports, inheritance, decorators, file outlines, and impact analysis. Use when exploring unfamiliar code or tracing relationships instead of grep or broad file reads.
---

# QDCG Code Graph Queries

Use `qdcg` for structural questions about a Python codebase: where a symbol is defined, who calls or references it, what it calls, imports/inheritance, decorated symbols, file outlines, and change impact. Fall back to grep or direct file reads for literal text, comments, strings, dynamic runtime behavior, or unresolved/external code.

## Prerequisites

- `qdcg` must be available on `PATH` (Python 3.13+ package).
- Run commands from the repository root or pass `--repo PATH`.
- Workspace state is stored under `<repo>/.qdcg/`.

Queries use the snapshot loaded by the per-project worker. Run `qdcg index --repo .` before the first query if `<repo>/.qdcg/` has no snapshot, and again after source changes. Queries read the cached in-memory graph and do not rescan or rebuild it.

```bash
qdcg index --repo .
qdcg --list-queries
```

`qdcg index` updates the running worker's graph, so no worker restart is needed after reindexing. If queries behave stale after upgrading/reinstalling `qdcg`, restart the worker, then index again:

```bash
qdcg shutdown --repo .
qdcg index --repo .
```

## Command Shape

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT]
```

- Output is JSON. Successful responses have `"status": true` and `"results"`; errors have `"status": false` and `"error"`.
- File arguments use repo-relative filesystem paths, e.g. `src/requests/models.py`.
- Symbol nodes include `file`, `name`, `line`, `end_line`, `qualified_name`, `kind`, `visibility`, `modifiers`, and `decorators`; definition/file-outline payloads also retain `start_line`.
- Qualified symbol names use the **repo-relative directory path** with dots, not the importable Python package name. Include every directory between the repo root and the file; do not strip `src/` or other layout directories.
- `-c` / `--context` meaning depends on the query:
  - Snippet queries (`find_def`, `find_refs`, `symbol_context`, `find_enclosing_symbol`): `-1` disables snippets, `0` returns stored snippet, positive adds surrounding lines.
  - `call_graph`, `find_dependents`: traversal depth (`0` uses default `3`).
  - `find_most_called`: top N (`0` uses default `10`).
  - Ignored by other queries.

### Qualified-name formatting by directory

qdcg builds qualified names from the path relative to the repository root:

| File path | Symbol | qdcg qualified name |
| --- | --- | --- |
| `api.py` | `request` | `api.request` |
| `requests/api.py` | `request` | `requests.api.request` |
| `src/requests/api.py` | `request` | `src.requests.api.request` |
| `src/requests/sessions.py` | `Session.request` | `src.requests.sessions.Session.request` |
| `src/requests/_types.py` | `is_prepared` | `src.requests._types.is_prepared` |
| `src/requests/__init__.py` | top-level `name` | `src.requests.name` (directory prefix only; no `.__init__`) |
| `tests/test_requests.py` | `test_name` | `tests.test_requests.test_name` |

Only include directories that exist in the repository path. For example, in a `src/`-layout repo, qdcg stores `src.requests.api.request`; querying `requests.api.request` also resolves via an unambiguous suffix fallback. Prefer the full repo-relative prefix when duplicate package paths could exist. For a flat repo, `requests/api.py` becomes `requests.api.request`.

If the exact prefix is unknown, discover it before guessing:

```bash
# Find the actual qualified name by symbol name
qdcg query find_symbols '^request$'

# Or inspect the file's symbols and line ranges
qdcg query file_summary src/requests/api.py

# Then query using the repo-relative directory prefix
qdcg query find_def src.requests.api.request
```

## Response Shapes

`qdcg` prints a worker envelope; query payloads live under `results`:

```json
{
  "format_version": 1,
  "id": 1,
  "status": true,
  "results": {}
}
```

Errors use `{"status": false, "error": "..."}`. The worker response does not include the query-level `op` field.

### Array payloads

`find_def` returns `results` as an array of definitions:

```json
{
  "file": "pkg/mod.py",
  "name": "func",
  "line": 10,
  "start_line": 10,
  "end_line": 20,
  "kind": "function",
  "qualified_name": "pkg.mod.func",
  "visibility": "unknown",
  "modifiers": [],
  "decorators": [{"name": "app.get", "args": "\"/\"", "line": 9}],
  "snippet": "..."
}
```

`snippet` is optional depending on `--context`.

`find_refs` returns `results` as an array grouped by file:

```json
[
  {
    "file": "pkg/caller.py",
    "references": [
      {"line": 42, "kind": "calls", "snippet": "..."}
    ]
  }
]
```

`references[].snippet` is optional. `find_refs` returns only semantic `calls`, `references`, `imports`, and `inherits` edges; structural `contains`/`defines` edges are excluded.

### Node-list payloads

Most queries return `results.nodes`. Symbol nodes use `file`, `line`, `name`, `qualified_name`, `kind`, `visibility`, `modifiers`, and `decorators`. Query-specific fields and payloads:

| Query | Payload / extra fields |
| --- | --- |
| `find_symbols`, `find_decorated` | `results.nodes`; includes `line` and `end_line` |
| `find_enclosing_symbol` | `results.nodes`; includes `file`, `line`, `start_line`, `end_line`, optional `snippet` |
| `find_most_called` | `results.nodes`; adds `call_count`, `caller_count` |
| `find_callers`, `find_callees` | `results.nodes`; adds optional `call_sites: [{line, column}]` |
| `find_imports`, `find_importers` | `results.nodes`; `kind: "file"`, optional `import_lines`; no `decorators` |
| `find_superclasses`, `find_subclasses` | `results.nodes`; adds optional `base_lines` |
| `find_overloads` | `results.nodes`; adds `role` (`overload` or `implementation`) |
| `find_overrides` | `results.nodes`; no extra fields |
| `file_context` | `results.nodes`; `file`, `line`, `start_line`, `end_line`, `name`, `qualified_name`, `kind`, visibility/modifiers/decorators |

Example `find_symbols` node:

```json
{
  "file": "pkg/mod.py",
  "line": 10,
  "end_line": 20,
  "name": "func",
  "qualified_name": "pkg.mod.func",
  "kind": "function",
  "visibility": "unknown",
  "modifiers": [],
  "decorators": []
}
```

### Graph payloads

`call_graph` and `find_dependents` return `results.nodes` and `results.edges`:

```json
{
  "nodes": [
    {
      "id": 0,
      "file": "pkg/mod.py",
      "line": 10,
      "end_line": 20,
      "name": "func",
      "qualified_name": "pkg.mod.func",
      "kind": "function",
      "visibility": "unknown",
      "modifiers": [],
      "decorators": [],
      "depth": 0
    }
  ],
  "edges": [
    {"src": 1, "dst": 0, "kind": "calls", "line": 42, "column": 8}
  ]
}
```

`find_dependents` includes `depth` on nodes; `call_graph` omits `depth`. Edge `src`/`dst` are node JSON IDs, not graph node IDs.

### File summary payload

`file_summary` returns `results` as an object:

```json
{
  "file": "pkg/mod.py",
  "name": "mod.py",
  "line_count": 120,
  "imports": [{"file": "pkg/other.py", "import_lines": [1]}],
  "symbols": [
    {
      "file": "pkg/mod.py",
      "line": 10,
      "start_line": 10,
      "end_line": 20,
      "name": "func",
      "qualified_name": "pkg.mod.func",
      "kind": "function",
      "visibility": "unknown",
      "modifiers": [],
      "decorators": []
    }
  ]
}
```

### Symbol context payload

`symbol_context` returns `results` as an object with query-specific arrays:

```json
{
  "symbol": "pkg.mod.func",
  "definitions": [],
  "references": [],
  "callers": [],
  "callees": [],
  "imports": [],
  "importers": [],
  "superclasses": [],
  "subclasses": [],
  "overrides": [],
  "overloads": []
}
```

`definitions` uses the `find_def` shape; `callers`/`callees`/hierarchy/`overrides`/`overloads` use node-list shapes; `imports`/`importers` use file-node shapes; `references` uses the `find_refs` shape.

## Choose the Query

| Goal                                          | Query                                                   |
| --------------------------------------------- | ------------------------------------------------------- |
| Locate a definition                           | `find_def <qualified-or-symbol>`                        |
| Search symbols by name regex                  | `find_symbols '<regex>'`                                |
| Find symbols by decorator regex               | `find_decorated '<regex>'`                              |
| Outline a file                                | `file_summary <file-or-module>`                         |
| List all nodes in a file                      | `file_context <file>`                                   |
| Find symbol containing file line              | `find_enclosing_symbol <path>:<line>`                   |
| Incoming references/calls/imports/inheritance | `find_refs <symbol>`                                    |
| Direct callers                                | `find_callers <symbol>`                                 |
| Direct callees                                | `find_callees <symbol>`                                 |
| Transitive outgoing calls                     | `call_graph <symbol> -c <depth>`                        |
| Transitive incoming dependents                | `find_dependents <symbol-or-file> -c <depth>`           |
| Files importing a module/file                 | `find_importers <file-or-module>`                       |
| Files imported by a module/file               | `find_imports <file-or-module>`                         |
| Direct superclasses / subclasses              | `find_superclasses <class>` / `find_subclasses <class>` |
| Overload declarations/implementation          | `find_overloads <qualified-name>`                       |
| Ancestor methods overridden                   | `find_overrides <class.method>`                         |
| Most-called symbols                           | `find_most_called <scope-or-""> -c <N>`                 |
| Compact symbol bundle                         | `symbol_context <symbol> -c <context>`                  |

## Examples

### Definitions and discovery

```bash
# Definition with surrounding source context
qdcg query find_def src.requests.models.Request -c 2

# Find candidate symbols by name regex
qdcg query find_symbols '^handle_.*'

# Find FastAPI-style routes by decorator name
qdcg query find_decorated '^app\.(get|post|put|delete)$'

# Resolve an error location to its enclosing symbol
qdcg query find_enclosing_symbol src/requests/models.py:420 -c 2
```

### References, calls, and impact

```bash
# Incoming references, calls, imports, and inheritance edges
qdcg query find_refs src.requests.models.Request

# Direct callers and callees
qdcg query find_callers src.requests.models.Request
qdcg query find_callees src.requests.sessions.Session.request

# Transitive call graph and reverse dependents
qdcg query call_graph src.requests.sessions.Session.request -c 2
qdcg query find_dependents src.requests.models.Request -c 2

# Rank global or scoped call hotspots
qdcg query find_most_called "" -c 10
qdcg query find_most_called ./src/requests -c 10
```

### Files, outlines, and imports

```bash
# Top-level outline of a file or module
qdcg query file_summary src/requests/models.py

# All extracted nodes in a file
qdcg query file_context src/requests/models.py

# Internal imports and importers
qdcg query find_imports src/requests/sessions.py
qdcg query find_importers src/requests/models.py
```

### Inheritance and overloads

```bash
# Direct class hierarchy neighbors
qdcg query find_superclasses src.requests.sessions.Session
qdcg query find_subclasses pkg.module.BaseClass

# Overload declarations/implementation and overridden ancestor methods
qdcg query find_overloads pkg.module.overloaded_function
qdcg query find_overrides pkg.module.Child.method
```

### Context bundle

```bash
# Definitions, references, callers/callees, imports, inheritance, overrides, overloads
qdcg query symbol_context src.requests.sessions.Session -c 0
```

## Recommended Workflow

1. Start from a file/line or symbol name:
   - file/line → `find_enclosing_symbol <path>:<line>`
   - file/name → `file_summary <file>` or `find_symbols '<regex>'`
2. Resolve exact identity with `find_def` or `find_symbols`.
3. Trace relationships with `find_callers` / `find_callees`, then expand with `call_graph` or `find_dependents`.
4. Use `symbol_context` when you need definitions, neighbors, and imports in one response.
5. Keep output focused: prefer `-c -1` for metadata-only snippets, small depth values, and scoped `find_most_called` paths instead of whole-repo scans.

### Avoid over-querying

- **Start broad, not narrow:** use `file_summary` to orient in a file and `symbol_context` for a starting symbol before running many small guesses.
- **Prefer fewer, targeted queries:** resolve the exact qualified name first, then query callers/callees/dependents once with a sensible depth. Avoid loops of exploratory queries over many candidate names.
- **If a query returns empty:** inspect the file with `file_summary` / `file_context` or resolve the symbol with `find_symbols`, then retry with the correct qualified name instead of trying multiple name variants blindly.
- **Do not probe aliases or inherited names blindly:** `agg = aggregate` or inherited `GroupByApply.agg` may resolve through inferred bindings/inheritance, but unnamed or dynamic aliases may not. Confirm the resolved target with `find_def`/`find_symbols`.
- **Verify impact in source when dynamic dispatch is involved:** static `find_callers` / `find_dependents` can miss instance calls whose receiver type is unknown or include imperfect matches. Spot-check key callers/dependents in the source files before finalizing conclusions.
- **Stop querying once you have enough evidence:** read the relevant source spans and synthesize the answer rather than executing another round of structural queries.

## Limitations and Gotchas

- Python is the supported language for symbols and semantic edges. JavaScript files appear as file nodes only.
- Semantic edges cover resolved repository-internal symbols only; external/stdlib calls and imports are omitted.
- `find_most_called` counts static call sites, ignores direct self-recursion, and reports both `call_count` and `caller_count`.
- `find_decorated` matches decorator names without `@`; decorator arguments are preserved in each result's `decorators` array.
- `find_dependents` traverses incoming `Calls`, `References`, `Inherits`, and `Imports`; edge `src` is the dependent and `dst` is the dependency.
- `find_imports` / `find_importers` only include resolved internal files.
- Decorators are syntactic metadata, not proof of runtime behavior; aliases and dynamic expressions may not resolve semantically.
- `find_callers` / `find_dependents` use receiver-type inference for local assignments, `with ... as`, return annotations, inherited methods, and simple aliases, but complex dynamic dispatch can still be missed.
- Qualified names follow repo-relative paths (including `src/`); unambiguous suffix queries like `requests.api.request` also resolve, but prefer the full prefix in multi-root layouts.
- Queries reflect the last explicit `qdcg index`; run it again after editing source files.
- If a result is empty for a symbol that clearly exists, try the full qualified name with `find_def` or inspect the file with `file_summary`/`file_context` before assuming absence.
