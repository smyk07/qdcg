# Query Reference

Run queries with:

```bash
qdcg query <qop> <symbol> [--repo PATH] [-c CONTEXT]
```

Use the following command to list all query operations from the CLI:

```bash
qdcg --list-queries
```

All query operations are read-only. `-c` / `--context` affects snippet-bearing queries and the traversal depth of `call_graph`; it is ignored by other operations.

## `find_def`

Find a definition by exact qualified name, then fall back to fuzzy name matching.

```bash
qdcg query find_def pkg.module.function --repo . -c 2
```

Returns definitions with file, line range, node kind, qualified name, and an optional snippet.

## `find_refs`

Find incoming references, calls, imports, and inheritance edges for a symbol.

```bash
qdcg query find_refs pkg.module.function --repo .
```

Returns references grouped by file. Each reference includes a line, edge kind, and optional snippet. Because edges do not yet store exact use-site locations, the reported line is the source node's start line.

## `find_callers`

Find functions that directly call a symbol.

```bash
qdcg query find_callers pkg.module.function --repo .
```

Returns direct callers as `nodes`, with file, line, name, qualified name, and kind.

## `find_callees`

Find functions directly called by a symbol.

```bash
qdcg query find_callees pkg.module.function --repo .
```

Returns direct callees as `nodes`, with file, line, name, qualified name, and kind.

## `find_importers`

Find files that directly import a file or module.

```bash
qdcg query find_importers pkg.module --repo .
```

Accepts file paths and Python module names. Returns importing files as `nodes`, with file, name, qualified name, and kind.

Only imports that resolve to indexed repository files are represented. External packages are not included.

## `find_imports`

Find files directly imported by a file or module.

```bash
qdcg query find_imports pkg.module --repo .
```

Accepts file paths and Python module names. Returns imported files as `nodes`, with file, name, qualified name, and kind.

Only imports that resolve to indexed repository files are represented.

## `find_superclasses`

Find the direct superclasses of a class.

```bash
qdcg query find_superclasses pkg.module.ClassName --repo .
```

Returns direct superclasses as `nodes`, with file, line, name, qualified name, and kind. Only direct inheritance edges are returned.

## `find_subclasses`

Find the direct subclasses of a class.

```bash
qdcg query find_subclasses pkg.module.ClassName --repo .
```

Returns direct subclasses as `nodes`, with file, line, name, qualified name, and kind. Only direct inheritance edges are returned.

## `call_graph`

Traverse outgoing `Calls` edges from a symbol using breadth-first search.

```bash
qdcg query call_graph pkg.module.function --repo . -c 3
```

The default depth is `3` when `--context 0` is used. A positive context value sets the traversal depth. Returns `nodes` and `edges`; nodes expose both `name` and `qualified_name`.

## `file_context`

List extracted non-file nodes in an exact file path, sorted by start line.

```bash
qdcg query file_context path/to/file.py --repo .
```

Returns `nodes` with start line, end line, name, qualified name, and kind.

## Output envelope

`qdcg` returns JSON. Query results are under `results`; errors use:

```json
{
  "status": false,
  "error": "operation not found"
}
```
