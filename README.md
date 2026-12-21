# QDCG

Queryable Directed Code Graph: indexes repositories and answers structural code queries for LLM agents.

Supported Languages: Python, JavaScript/JSX

## Install

Requires Python 3.10 or newer.

```bash
pip install qdcg
```

## Quick start

### Use with an agent

QDCG ships with a skill that teaches coding agents when and how to query the graph automatically.

Install the skill into your repository:

```bash
qdcg --install-skill
```

Build or refresh the graph in advance:

```bash
qdcg index
```

Start your agent in the repository with project skills enabled (for example Pi loads project skills from `.agents/skills/`). Then ask a structural question; the skill routes the agent to qdcg automatically:

### Try it out yourself

```bash
# Build or refresh the graph for a repository
qdcg index

# Find a definition of a symbol
qdcg query find_def pkg.module.function
```

## Documentation

[Documentation index available here](https://github.com/smyk07/qdcg/blob/v0.0.2/docs/README.md)

---

Diploma Capstone Project by Samyak Bambole, Saransh Mhadaye, Soham Geedh and Aayush Rane.
