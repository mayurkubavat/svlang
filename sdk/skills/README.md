# svlang-sdk Agent Skills

Bundled AI coding agent skills for building EDA tools, compiler passes, C/C++/Python/Rust bindings, UPF/RTL analyzers, and MCP servers on top of `svlang-sdk`.

## Available Skills

| Skill | Entrypoint | Description |
| :--- | :--- | :--- |
| `svlang-sdk` | [`svlang-sdk/SKILL.md`](svlang-sdk/SKILL.md) | Complete engineering guide to the `svlang-sdk` C++23 spine, frozen C11 ABI (`libsvlang_sdk_c`), OpenUSD-style overlays, 6-SPI microkernel plugins, Arrow C Data Interface export, Salsa-style incremental queries, and macro-safe `AtomicChange` refactoring. |

## Installing the Skill in Your Agent Environment

Copy or symlink `skills/svlang-sdk` into your agent's skills directory (for example `.agents/skills/` in a workspace or `~/.agents/skills/` globally):

```bash
# Workspace-local install
mkdir -p .agents/skills
ln -s /path/to/svlang/sdk/skills/svlang-sdk .agents/skills/svlang-sdk

# Or user-global install
mkdir -p ~/.agents/skills
ln -s /path/to/svlang/sdk/skills/svlang-sdk ~/.agents/skills/svlang-sdk
```

Once installed, the agent reads `svlang-sdk/SKILL.md` first and loads only the specific `references/*.md` files required for your task.
