# TCP File Transfer CLI

This project targets Linux and C++20. It provides `tcli-server`, which stores files
durably, and `tcli`, the interactive client. They speak protocol V1 over TLS 1.3.
See [how to run them](docs/USAGE.md).

## Before editing

- Read the [architecture](docs/ARCHITECTURE.md), [wire protocol](docs/PROTOCOL.md)
  and relevant [design decisions](docs/DECISIONS.md). Check the working tree for
  changes and preserve unrelated work.
- Follow the approved scope. Discuss changes to the protocol, architecture or
  dependencies with the owner first. Preserve the README unless asked to edit it.
- If present, consult `TASKS.md` for scope and progress and `.codex/WORKFLOW.md`
  for local review instructions. A clean checkout can build and test without either.

## Engineering rules

- Keep the codec independent of sockets and storage. Use RAII and make ownership explicit.
- Check lengths before allocation. Consume at most one frame per call and preserve
  trailing input. Distinguish recoverable metadata errors from fatal framing failures.
- Keep file bytes and the digest outside control frames. An upload must wait for
  READY, even for an empty file. Account for each byte exactly once on partial writes.
- Never log credentials or file contents. Use synthetic data in tests.

## Verification

Use CMake 3.24 or newer. CMake uses an installed nlohmann/json 3.11 or newer
when available and otherwise fetches the pinned release.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

Run the relevant tests after changes. Report the commands, results and any skipped
checks. Obtain independent review before accepting implementation changes. Commit
or push only with the owner's authorization.

## Agent skills

### Issue tracker

Issues and specs are local markdown files under `.scratch/<feature>/`. See `docs/agents/issue-tracker.md`.

### Triage labels

Default vocabulary (`needs-triage`, `needs-info`, `ready-for-agent`, `ready-for-human`, `wontfix`), recorded as a `Status:` line. See `docs/agents/triage-labels.md`.

### Domain docs

Single-context: a root `GLOSSARY.md` (created when needed) and the decision log in `docs/DECISIONS.md`. See `docs/agents/domain.md`.
