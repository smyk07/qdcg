---
name: qdcg
description: Query Python and JavaScript/JSX repositories structurally with the qdcg CLI for definitions, references, call graphs, imports, inheritance, decorators, file outlines, and impact analysis. Use when exploring unfamiliar code or tracing relationships instead of grep or broad file reads.
---

# QDCG Code Graph Queries

Use `qdcg` for structural questions about a Python or JavaScript/JSX codebase: definitions, callers/callees, references, call graphs, imports, inheritance, decorators, file outlines, and impact. Use grep/reads for literal text, comments, strings, dynamic runtime behavior, or unresolved/external code.

## Prerequisites

- `qdcg` must be on `PATH`; run from the repo root or pass `--repo PATH`.
- State lives in `<repo>/.qdcg/`.
- Run `qdcg index --repo .` before the first query if no snapshot exists, and again after source changes. Queries use the worker's cached graph and do not rescan/reindex.
- `qdcg index` updates the running worker; no restart is needed. If stale after upgrading/reinstalling, run `qdcg shutdown --repo .` then `qdcg index --repo .`.

```bash
qdcg index --repo .
qdcg --list-queries
```

## Command Shape

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT] [--filter EXPR]
```

- Output is JSON: `{"format_version":1,"id":1,"status":true,"results":...}`. Errors use `{"status":false,"error":"..."}`; worker responses have no query-level `op`.
- File arguments are repo-relative paths (`src/requests/models.py`).
- Qualified names follow repo-relative directories with dots, including `src/` if present. Unambiguous suffix queries like `requests.api.request` also resolve, and semantic imports map unique source-root prefixes (`from requests.models import ...` → `src.requests.models`); ambiguous roots stay unresolved, so prefer full prefixes when duplicates exist.
  - `src/requests/sessions.py` + `Session.request` → `src.requests.sessions.Session.request`
  - `src/requests/__init__.py` + top-level `name` → `src.requests.name`
  - `tests/test_requests.py` + `test_name` → `tests.test_requests.test_name`
  - JS/JSX: `src/components/Button.jsx` + `Button` → `src.components.Button.Button`; module names omit extension (`src.app` → `src/app.js`).
- `-c` / `--context`: snippet lines for `find_def`/`find_refs`/`symbol_context`/`find_enclosing_symbol` (`-1` off, `0` stored snippet, `>0` expand); depth for `call_graph`/`find_dependents`/`impact_analysis` (`0` → 3); top N for `find_most_called` (`0` → 10).
- `--filter EXPR` filters `results` client-side; envelope/errors preserved. Syntax: fields, `[]`, projections `{a,b}`, and keyed/nested entries `{nodes: nodes[].{id,file,line}, edges: edges[].{src,dst,kind,line}}` (optional `[selector]` grouping allowed in keyed values). Projections keep only listed fields; fields absent from an object are omitted. Array-root results (`find_def`, `find_refs`) start with `[]`; object-root results (`nodes`, `nodes+edges`, `file_summary`, `symbol_context`) select fields first (`nodes[]`, `{...}`). When keeping `edges`, include `id` on `nodes` so numeric `src`/`dst` stay interpretable; keyed missing paths/invalid syntax exit nonzero.

## Output Filtering

```bash
qdcg query find_symbols '^parse' --filter 'nodes[].{file,line,name,qualified_name}'
qdcg query find_refs pkg.mod.func --filter '[].{file,references: [references[].{line,kind,snippet}]}'
qdcg query find_dependents pkg.mod.func -c 2 --filter '{nodes: nodes[].{id,qualified_name,depth}, edges: edges[].{src,dst,kind,line}}'
qdcg query impact_analysis pkg.mod.func -c 3 --filter '{targets,summary,direct: direct_dependents[].{qualified_name,file,line},files: affected_files,module_importers}'
qdcg query file_summary pkg/mod.py --filter '{file,symbols: [symbols[].{name,qualified_name,line,end_line}]}'
qdcg query find_imports pkg/mod.py --filter 'nodes[].{file,import_lines}'
qdcg query find_def pkg.mod.func --filter '[].{file,line,qualified_name}'
```

Filtering is display-only: it is not sent to the worker and does not reduce index/IPC work.

## Response Shapes

All query payloads are under `results`. Common symbol fields: `file`, `name`, `line`, `end_line`, `qualified_name`, `kind`, `visibility`, `modifiers`, `decorators`; definition/file-outline results also retain `start_line`.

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

| Query                                  | `results` payload                                                                                                                                           |
| -------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `find_def`                             | Array: `{file,name,line,start_line,end_line,kind,qualified_name,visibility,modifiers,decorators,snippet?}`                                                  |
| `find_refs`                            | Array: `{file,references:[{line,kind,snippet?}]}`; semantic edges only                                                                                      |
| `find_symbols`, `find_decorated`       | `nodes`: symbol fields                                                                                                                                      |
| `find_enclosing_symbol`                | `nodes`: `{file,line,start_line,end_line,name,qualified_name,kind,visibility,modifiers,decorators,snippet?}`                                                |
| `find_most_called`                     | `nodes`: symbol fields + `call_count`, `caller_count`                                                                                                       |
| `find_callers`, `find_callees`         | `nodes`: symbol fields + optional `call_sites:[{line,column}]`                                                                                              |
| `find_imports`, `find_importers`       | `nodes`: `{file,name,qualified_name,kind:"file",visibility,modifiers,import_lines?}` (no decorators)                                                        |
| `find_superclasses`, `find_subclasses` | `nodes`: symbol fields + optional `base_lines`                                                                                                              |
| `find_overloads`                       | `nodes`: symbol fields + `role` (`overload`/`implementation`)                                                                                               |
| `find_overrides`                       | `nodes`: symbol fields                                                                                                                                      |
| `file_context`                         | `nodes`: `{file,line,start_line,end_line,name,qualified_name,kind,visibility,modifiers,decorators}`                                                         |
| `call_graph`, `find_dependents`        | `{nodes:[node+id],edges:[{src,dst,kind,line,column}]}`; `find_dependents` adds `depth`; edge `src` is dependent, `dst` is dependency; ids are JSON node ids |
| `file_summary`                         | `{file,name,line_count,imports:[{file,import_lines}],symbols:[symbol fields]}`                                                                              |
| `symbol_context`                       | `{symbol,definitions,references,callers,callees,imports,importers,superclasses,subclasses,overrides,overloads}`                                             |

## Choose the Query

| Goal                            | Query                                                               |
| ------------------------------- | ------------------------------------------------------------------- |
| Locate definition               | `find_def <qualified-or-symbol>`                                    |
| Search symbols by name regex    | `find_symbols '<regex>'`                                            |
| Find symbols by decorator regex | `find_decorated '<regex>'`                                          |
| Outline file                    | `file_summary <file-or-module>`                                     |
| List all nodes in file          | `file_context <file>`                                               |
| Symbol at file line             | `find_enclosing_symbol <path>:<line>`                               |
| Incoming semantic edges         | `find_refs <symbol>`                                                |
| Direct callers / callees        | `find_callers <symbol>` / `find_callees <symbol>`                   |
| Outgoing call graph             | `call_graph <symbol> -c <depth>`                                    |
| Reverse dependency impact       | `find_dependents <symbol-or-file> -c <depth>`                       |
| Importers / imports             | `find_importers <file-or-module>` / `find_imports <file-or-module>` |
| Direct hierarchy                | `find_superclasses <class>` / `find_subclasses <class>`             |
| Overloads / overrides           | `find_overloads <qualified-name>` / `find_overrides <class.method>` |
| Call hotspots                   | `find_most_called <scope-or-""> -c <N>`                             |
| Compact context bundle          | `symbol_context <symbol> -c <context>`                              |

## Examples

```bash
qdcg query find_def src.requests.models.Request -c 2
qdcg query find_symbols '^handle_.*'
qdcg query find_decorated '^app\.(get|post)$'
qdcg query find_enclosing_symbol src/requests/models.py:420 -c 2
qdcg query find_refs src.requests.models.Request
qdcg query find_callers src.requests.models.Request
qdcg query find_callees src.requests.sessions.Session.request
qdcg query call_graph src.requests.sessions.Session.request -c 2
qdcg query find_dependents src.requests.models.Request -c 2
qdcg query impact_analysis src.requests.models.Request -c 2
qdcg query find_most_called "" -c 10
qdcg query find_most_called ./src/requests -c 10
qdcg query find_imports src/requests/sessions.py
qdcg query find_importers src/requests/models.py
qdcg query find_superclasses src.requests.sessions.Session
qdcg query find_subclasses pkg.module.BaseClass
qdcg query find_overloads pkg.module.overloaded_function
qdcg query find_overrides pkg.module.Child.method
qdcg query file_context src/requests/models.py
qdcg query file_summary src/requests/models.py
qdcg query symbol_context src.requests.sessions.Session -c 0
```

## Workflow

1. Start with `file_summary`, `symbol_context`, or `find_enclosing_symbol`/`find_symbols`.
2. Resolve exact identity with `find_def` or `find_symbols`; if a query is empty, inspect the file/symbols rather than trying many name variants.
3. **Signature/impact questions:** run `impact_analysis <target> -c <depth>` once with a compact `--filter` (see Output Filtering above). Only drill into a specific node afterward with `find_callers`/`find_refs`/`find_dependents`; do not run `impact_analysis`, `find_dependents`, and `call_graph` for the same target unless the first result is insufficient.
4. **Tracing questions:** use `find_callers`/`find_callees` once, then `call_graph`/`find_dependents` only if needed. Reuse returned paths instead of re-querying the same symbols.
5. Use `-c -1` for metadata-only snippets and `--filter` to keep output compact. Preserve only identity fields needed for follow-ups.
6. **Minimize redundant verification:** trust `file:line`/relations from resolved exact symbols. Verify in source only for dynamic dispatch/unknown receivers, ambiguous name matches, test fixtures/reexports, or key call sites that affect the conclusion. Do not re-grep every result.
7. Stop querying once evidence is sufficient. Avoid blindly probing aliases/inherited names; confirm resolved targets first. Keep structural exploration to roughly 1–2 query rounds (at most ~3 before source reading); fewer targeted queries beat exhaustive loops.

## Limitations and Gotchas

- Supports Python and JavaScript/JSX. JS/JSX: ESM + CommonJS (`require`, `module.exports`, `exports.*`, re-export chains, `export * as namespace`), relative/package imports (path aliases, package.json `imports`, workspace/`node_modules` exports), decorators, computed/static keys, destructuring/rest/spread, chained calls, array/object/Map/Set element flow, prototype/object/export assignment methods (`View.prototype.x`, `app.x`, `exports.x`), constructor/object `this`, scoped reassignments, fixed-point parameter/return/field inference, lexical arrow `this`, concise arrow returns, named function-expression self-references, `extends`, and JSX component refs (`references`). Dynamic imports/runtime computed methods, anonymous default exports/classes, optional chaining edge cases, overloads, complex dynamic dispatch/mixins/prototype mutation, cyclic/fully dynamic cross-file flows, and TypeScript are unresolved. External/stdlib calls/imports are omitted unless target files are indexed.
- `find_refs` returns only semantic `calls`, `references`, `imports`, and `inherits` edges (no structural `contains`).
- `find_dependents` traverses incoming `Calls`, `References`, `Inherits`, and `Imports`; edge `src` = dependent, `dst` = dependency. In `impact_analysis`, `affected_files[].count` counts dependent nodes in that file, not edges; separate graph-resolved callers from source-verified dynamic/runtime callers.
- Python receiver inference covers local assignments, `with ... as`, annotations, keyword/wrapper parameter flow, `self`/class fields, `self`/`super()` args, inferred return/field chains (including cross-file target facts), inherited methods, simple aliases, unique overrides; JS covers constructors, class aliases, prototype/object methods, `this`/fields, namespace/CommonJS receivers, local reassignments, destructured/object-literal wrappers, and return/field chains. Complex dynamic dispatch can be missed.
- `find_most_called` counts static call sites, ignores direct self-recursion, reports `call_count`/`caller_count`; `find_decorated` matches names without `@` and includes raw `args` in `decorators`.
- `find_imports`/`find_importers` include only resolved indexed files (relative, aliases, package imports, workspace/`node_modules` when indexed); names follow repo-relative paths/module names with unambiguous suffix fallback. External packages whose files are not indexed are omitted. Python `__init__.py` re-export chains are not followed as symbol calls (JS local/barrel re-exports are); `impact_analysis.module_importers` reports file-level importers separately.
- Queries reflect the last explicit `qdcg index`; run it again after editing source. If a symbol seems missing, try its full qualified name or inspect the file before assuming absence.
