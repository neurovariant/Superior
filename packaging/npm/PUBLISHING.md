# Building and publishing the npm package

The `@neurovariant/sup` npm packages bundle verified binaries from a Superior GitHub release (or a local directory containing `sup-*.tar.gz` and `SHA256SUMS`).

You need publish access to the `@neurovariant` npm scope.

> Do not publish any prebuilt `0.3.3` tarballs. The `v0.3.3` `linux-arm64` binary linked against `GLIBC_2.38` / `GLIBCXX_3.4.32`. Build and publish from `v0.4.0` or later (built inside `ubuntu:22.04` containers with ELF `GLIBC <= 2.35` checks).

## Build tarballs locally

From the repository root, using a local release-assets directory:

```sh
node packaging/npm/build.cjs 0.4.0 --assets-dir /path/to/release-assets --out-dir /path/to/npm-dist
```

To download release assets from GitHub Releases for tag `v0.4.0` into a chosen output directory:

```sh
node packaging/npm/build.cjs 0.4.0 --out-dir /path/to/npm-dist
```

Omit `--out-dir` to pack into a fresh temporary directory. Positional arguments (`node packaging/npm/build.cjs <version> [release-assets-dir] [output-dir]`) also work; pass `""` for the second argument if you omit the local directory while passing a positional output directory.

## Publish order

Publish the three platform packages before the main package so `@neurovariant/sup`'s `optionalDependencies` resolve immediately:

```sh
npm publish /path/to/npm-dist/neurovariant-sup-linux-x64-0.4.0.tgz --access public
npm publish /path/to/npm-dist/neurovariant-sup-linux-arm64-0.4.0.tgz --access public
npm publish /path/to/npm-dist/neurovariant-sup-darwin-arm64-0.4.0.tgz --access public
npm publish /path/to/npm-dist/neurovariant-sup-0.4.0.tgz --access public
```

Replace `0.4.0` with the release version. npm versions cannot be republished once published. Linux compatibility requirements match the GitHub release binaries.

## Automated tests

Run the packaging test suite from the repository root (requires Node.js 18+ and `npm`, no third-party dependencies):

```sh
node --test packaging/npm/test/*.test.cjs
```

## Automated publishing via `.github/workflows/release.yml`

The `publish-npm` job is already wired into `.github/workflows/release.yml`:

- On every stable `v*` tag push (non-prerelease), it runs the packaging test suite, packs all four `.tgz` archives from `superior-release-bundle`, and uploads them as the `superior-npm-packages` workflow artifact.
- If `secrets.NPM_TOKEN` is set in repository secrets, it publishes all four packages automatically (`--access public`), skipping any version already present on npm.
- If you configure npm Trusted Publishing (OIDC) for the four `@neurovariant/sup*` packages on npmjs.com, set repository variable `NPM_TRUSTED_PUBLISHING=true` (no `NPM_TOKEN` secret required) to publish with `--access public --provenance`.
- To publish an already-tagged release after adding npm credentials, trigger **Superior Release** via `workflow_dispatch` with `tag=v0.4.0` and `publish_npm=true`.
