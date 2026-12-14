# QDCG

Queryable Directed Code Graph: indexes repositories and answers structural code queries for LLM agents.

## Install

Requires Python 3.13 or newer.

```bash
pip install qdcg
```

## Quick start

### Use with an agent

[Work In Progress](https://github.com/smyk07/qdcg/issues/8)

### Try it out yourself

```bash
# Build or refresh the graph for a repository
qdcg index

# Find a definition and include two lines of snippet context
qdcg query find_def pkg.module.function
```

## Documentation

- [Documentation index](docs/README.md)
- [CLI reference](docs/cli.md)
- [Query reference](docs/queries.md)
- [Building from source](docs/building.md)
- [Development notes](docs/development.md)
- [Related work](docs/related-work.md)

---

Diploma Capstone Project by Samyak Bambole, Saransh Mhadaye, Soham Geedh and Aayush Rane.
