# Domain Docs

How the engineering skills should consume this repo's domain documentation when exploring the codebase.

## Before exploring, read these

- **`GLOSSARY.md`** at the repo root, if it exists.
- **`docs/ARCHITECTURE.md`** and **`docs/PROTOCOL.md`**: the architecture and the V1 wire protocol.
- **`docs/DECISIONS.md`**: the numbered decision log. Read the entries that touch the area you're about to work in.

If `GLOSSARY.md` doesn't exist, **proceed silently**. Don't flag its absence; don't suggest creating it upfront. The `/domain-modeling` skill (reached via `/grill-with-docs` and `/improve-codebase-architecture`) creates it lazily when terms actually get resolved.

## File structure

Single-context repo:

```
/
├── GLOSSARY.md            ← created when first needed
├── docs/
│   ├── ARCHITECTURE.md
│   ├── PROTOCOL.md
│   └── DECISIONS.md       ← decision log (this repo's ADRs)
├── include/
├── src/
└── tests/
```

## Decisions live in `docs/DECISIONS.md`, not `docs/adr/`

This repo keeps its architectural decisions as numbered entries in `docs/DECISIONS.md` (`## NNN · Title`, followed by a `**Status · date**` line). Do not create a `docs/adr/` directory.

When a skill would record an ADR, propose a new entry with the next number in that same format instead, and add it only after the owner approves it: `AGENTS.md` requires changes to the protocol, architecture or dependencies to be discussed with the owner first.

## Use the glossary's vocabulary

When your output names a domain concept (in an issue title, a refactor proposal, a hypothesis, a test name), use the term as defined in `GLOSSARY.md`, or as used in `docs/PROTOCOL.md` and `docs/ARCHITECTURE.md` (READY, reservation, namespace, digest, ...). Don't drift to synonyms the docs explicitly avoid.

If the concept you need isn't in the glossary yet, that's a signal: either you're inventing language the project doesn't use (reconsider) or there's a real gap (note it for `/domain-modeling`).

## Flag decision conflicts

If your output contradicts an existing decision, surface it explicitly rather than silently overriding:

> _Contradicts decision 002 (reserve the destination before READY), but worth reopening because…_
