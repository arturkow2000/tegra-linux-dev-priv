# tegra-linux-dev

Development environment (devcontainer, Nix flake, justfile) for the Linux
kernel tree in `external/linux` (separate git repository).

## Linux kernel (external/linux)

Kernel guidance for AI assistants:

@external/linux/AGENTS.md
@external/linux/Documentation/process/coding-assistants.rst

When working on files under `external/linux`:

- Follow `Documentation/process/coding-style.rst` and the style of the
  surrounding code. Run `scripts/checkpatch.pl --strict` on changes.
- Do not reformat whole existing files with clang-format; only format the
  lines being changed.
- Kernel commits: never add `Signed-off-by:` and do not add a
  `Co-Authored-By: Claude` trailer. Follow
  `Documentation/process/generated-content.rst` for disclosing AI assistance;
  leave final tags to the human submitter.
- Never send patches or emails upstream.
