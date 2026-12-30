# @neurovariant/sup

Fast local code search CLI and MCP server for developers and AI coding agents.

This package installs prebuilt `sup` and `sup-mcp` binaries through platform `optionalDependencies`. It runs no install scripts and requires no compiler.

Supported platforms:
- Linux x64 (glibc)
- Linux arm64 (glibc)
- macOS arm64 (Apple Silicon)

Linux musl (such as Alpine), Intel macOS, and Windows are not supported by prebuilt npm binaries.

## Install

```sh
npm install -g @neurovariant/sup
# or
bun add -g @neurovariant/sup
```

Run a search:

```sh
sup "pattern" .
```

Or run once without a global install:

```sh
npx @neurovariant/sup "pattern" .
bunx @neurovariant/sup "pattern" .
```

## MCP server

Connect an MCP client with `sup-mcp` or `sup mcp`.

See the [project README](https://github.com/neurovariant/Superior#readme) for usage and client setup. The `supd` HTTP search daemon is distributed via Homebrew, Docker, or source builds.
