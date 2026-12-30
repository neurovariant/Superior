'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const zlib = require('node:zlib');
const { execFileSync, spawnSync } = require('node:child_process');

const build = require('../build.cjs');
const launch = require('../launch.cjs');

const PKG_DIR = path.resolve(__dirname, '..');
const REPO_ROOT = path.resolve(PKG_DIR, '../..');

function makeTempDir(prefix) {
  return fs.mkdtempSync(path.join(os.tmpdir(), prefix));
}

function sha256(buf) {
  return crypto.createHash('sha256').update(buf).digest('hex');
}

function createSyntheticReleaseAssets(baseDir, options = {}) {
  const assetsDir = path.join(baseDir, 'release-assets');
  const stageDir = path.join(baseDir, 'asset-stage');
  fs.mkdirSync(assetsDir, { recursive: true });
  fs.mkdirSync(stageDir, { recursive: true });

  const sumLines = [];

  for (const targetInfo of build.TARGETS) {
    const archiveName = `sup-${targetInfo.target}.tar.gz`;
    const rootFolder = `sup-${targetInfo.target}`;
    const targetStage = path.join(stageDir, targetInfo.target);
    const folderPath = path.join(targetStage, rootFolder);
    fs.mkdirSync(folderPath, { recursive: true });

    const override = (options.targetOverrides && options.targetOverrides[targetInfo.target]) || {};

    if (override.customArchiveBuilder) {
      override.customArchiveBuilder(path.join(assetsDir, archiveName), targetStage);
    } else {
      const supContent =
        override.sup !== undefined
          ? override.sup
          : `#!/bin/sh\nprintf "sup ${options.version || '0.4.0'} (${targetInfo.target}) %s\\n" "$*"\n`;
      const mcpContent =
        override.supMcp !== undefined
          ? override.supMcp
          : `#!/bin/sh\nprintf "sup-mcp ${options.version || '0.4.0'} (${targetInfo.target}) %s\\n" "$*"\n`;

      if (supContent === 'SYMLINK') {
        fs.writeFileSync(path.join(folderPath, 'real-sup'), '#!/bin/sh\nexit 0\n');
        fs.symlinkSync('real-sup', path.join(folderPath, 'sup'));
      } else if (supContent !== null) {
        fs.writeFileSync(path.join(folderPath, 'sup'), supContent);
        fs.chmodSync(path.join(folderPath, 'sup'), 0o755);
      }

      if (mcpContent === 'SYMLINK') {
        fs.writeFileSync(path.join(folderPath, 'real-mcp'), '#!/bin/sh\nexit 0\n');
        fs.symlinkSync('real-mcp', path.join(folderPath, 'sup-mcp'));
      } else if (mcpContent !== null) {
        fs.writeFileSync(path.join(folderPath, 'sup-mcp'), mcpContent);
        fs.chmodSync(path.join(folderPath, 'sup-mcp'), 0o755);
      }

      fs.writeFileSync(path.join(folderPath, 'LICENSE'), 'MIT\n');
      fs.writeFileSync(path.join(folderPath, 'README.md'), '# Superior\n');

      execFileSync('tar', ['-C', targetStage, '-czf', path.join(assetsDir, archiveName), rootFolder]);
    }

    const bytes = fs.readFileSync(path.join(assetsDir, archiveName));
    if (options.omitSumFor !== archiveName) {
      let digest = sha256(bytes);
      if (options.corruptSumFor === archiveName) {
        digest = digest[0] === '0' ? `1${digest.slice(1)}` : `0${digest.slice(1)}`;
      }
      sumLines.push(`${digest}  ${archiveName}`);
    }
  }

  fs.writeFileSync(path.join(assetsDir, 'SHA256SUMS'), `${sumLines.join('\n')}\n`);
  return assetsDir;
}

function fakePackImpl(dir, outDir, manifest) {
  const filename = build.getExpectedTarballName(manifest.name, manifest.version);
  const dest = path.join(outDir, filename);
  fs.writeFileSync(dest, JSON.stringify(manifest));
  return dest;
}

test('parseArgs handles flags, positional args, omitted assetsDir with outDir, and errors', () => {
  assert.deepEqual(build.parseArgs(['--help']), {
    help: true,
    version: null,
    assetsDir: null,
    outDir: null,
  });
  assert.deepEqual(build.parseArgs(['-h']), {
    help: true,
    version: null,
    assetsDir: null,
    outDir: null,
  });

  // Flag syntax (including omitting --assets-dir while specifying --out-dir)
  assert.deepEqual(build.parseArgs(['0.4.0', '--out-dir', '/tmp/out']), {
    help: false,
    version: '0.4.0',
    assetsDir: null,
    outDir: '/tmp/out',
  });
  assert.deepEqual(build.parseArgs(['--version=0.4.0-rc.1', '--assets-dir=/tmp/assets', '-o', '/tmp/out']), {
    help: false,
    version: '0.4.0-rc.1',
    assetsDir: '/tmp/assets',
    outDir: '/tmp/out',
  });
  assert.deepEqual(build.parseArgs(['0.4.0', '--local-dir', '/a', '--output-dir=/b']), {
    help: false,
    version: '0.4.0',
    assetsDir: '/a',
    outDir: '/b',
  });

  // Positional syntax including empty string placeholder for omitted localDir
  assert.deepEqual(build.parseArgs(['0.4.0']), {
    help: false,
    version: '0.4.0',
    assetsDir: null,
    outDir: null,
  });
  assert.deepEqual(build.parseArgs(['0.4.0', '/tmp/assets', '/tmp/out']), {
    help: false,
    version: '0.4.0',
    assetsDir: '/tmp/assets',
    outDir: '/tmp/out',
  });
  assert.deepEqual(build.parseArgs(['0.4.0', '', '/tmp/out']), {
    help: false,
    version: '0.4.0',
    assetsDir: null,
    outDir: '/tmp/out',
  });

  // Invalid inputs
  assert.throws(() => build.parseArgs([]), /Missing release version/);
  assert.throws(() => build.parseArgs(['v0.4.0']), /without a leading "v"/);
  assert.throws(() => build.parseArgs(['0.3']), /Invalid semver/);
  assert.throws(() => build.parseArgs(['0.4.0', '--unknown']), /Unknown option/);
  assert.throws(() => build.parseArgs(['0.4.0', '--out-dir']), /Missing value for --out-dir/);
  assert.throws(() => build.parseArgs(['0.4.0', '--out-dir', '/a', '--out-dir', '/b']), /Duplicate --out-dir/);
  assert.throws(() => build.parseArgs(['0.4.0', '/a', '/b', '/c']), /Unexpected extra argument/);
});

test('parseSha256Sums normalizes valid formats and rejects malformed or conflicting lines', () => {
  const h1 = 'A'.repeat(64);
  const h2 = 'b'.repeat(64);
  const parsed = build.parseSha256Sums(
    `\r\n${h1} *./sup-linux-x86_64.tar.gz\r\n${h2}  sup-macos-arm64.tar.gz\n`
  );
  assert.equal(parsed.get('sup-linux-x86_64.tar.gz'), 'a'.repeat(64));
  assert.equal(parsed.get('sup-macos-arm64.tar.gz'), h2);

  assert.throws(() => build.parseSha256Sums('   \n\n'), /empty/);
  assert.throws(() => build.parseSha256Sums('not-a-hash  file.tar.gz\n'), /Malformed SHA256SUMS/);
  assert.throws(
    () => build.parseSha256Sums(`${'a'.repeat(64)}  dup.tar.gz\n${'b'.repeat(64)}  dup.tar.gz\n`),
    /Conflicting SHA256SUMS/
  );
});

test('assertSafeTarEntries accepts normal paths and blocks traversal or absolute entries', () => {
  assert.doesNotThrow(() =>
    build.assertSafeTarEntries(['sup-linux-x86_64/', 'sup-linux-x86_64/sup', 'sup-linux-x86_64/sup-mcp'], 'a.tar.gz')
  );
  assert.throws(() => build.assertSafeTarEntries(['../escape'], 'a.tar.gz'), /path traversal/);
  assert.throws(() => build.assertSafeTarEntries(['sup-linux-x86_64/../../escape'], 'a.tar.gz'), /path traversal/);
  assert.throws(() => build.assertSafeTarEntries(['/etc/passwd'], 'a.tar.gz'), /unsafe archive path/);
});

test('manifest builders set exact platform metadata and zero install scripts', () => {
  const linuxX64 = build.buildPlatformManifest(build.TARGETS[0], '0.4.0');
  assert.equal(linuxX64.name, '@neurovariant/sup-linux-x64');
  assert.deepEqual(linuxX64.os, ['linux']);
  assert.deepEqual(linuxX64.cpu, ['x64']);
  assert.deepEqual(linuxX64.libc, ['glibc']);
  assert.equal(linuxX64.scripts, undefined);
  assert.deepEqual(linuxX64.publishConfig, { access: 'public' });

  const darwinArm64 = build.buildPlatformManifest(build.TARGETS[2], '0.4.0');
  assert.equal(darwinArm64.name, '@neurovariant/sup-darwin-arm64');
  assert.deepEqual(darwinArm64.os, ['darwin']);
  assert.deepEqual(darwinArm64.cpu, ['arm64']);
  assert.equal('libc' in darwinArm64, false);
  assert.equal(darwinArm64.scripts, undefined);

  const mainManifest = build.buildMainManifest('0.4.0', {
    '@neurovariant/sup-linux-x64': '0.4.0',
    '@neurovariant/sup-linux-arm64': '0.4.0',
    '@neurovariant/sup-darwin-arm64': '0.4.0',
  });
  assert.equal(mainManifest.name, '@neurovariant/sup');
  assert.equal(mainManifest.version, '0.4.0');
  assert.equal(mainManifest.scripts, undefined);
  assert.deepEqual(mainManifest.bin, { sup: 'bin/sup.cjs', 'sup-mcp': 'bin/sup-mcp.cjs' });
  assert.deepEqual(mainManifest.engines, { node: '>=18' });
  assert.deepEqual(mainManifest.optionalDependencies, {
    '@neurovariant/sup-linux-x64': '0.4.0',
    '@neurovariant/sup-linux-arm64': '0.4.0',
    '@neurovariant/sup-darwin-arm64': '0.4.0',
  });
});

test('buildPackages packs all 4 real npm tarballs with expected manifests, permissions, and runnable bins', async () => {
  const tmp = makeTempDir('sup-build-e2e-');
  try {
    const assetsDir = createSyntheticReleaseAssets(tmp, { version: '0.4.0' });
    const outDir = path.join(tmp, 'out');

    const result = await build.buildPackages({
      version: '0.4.0',
      assetsDir,
      outDir,
      repoRoot: REPO_ROOT,
      pkgDir: PKG_DIR,
    });

    assert.equal(result.version, '0.4.0');
    assert.equal(result.outDir, outDir);
    assert.equal(result.tarballs.platform.length, 3);
    assert.equal(result.allTarballs.length, 4);

    const expectedNames = [
      'neurovariant-sup-linux-x64-0.4.0.tgz',
      'neurovariant-sup-linux-arm64-0.4.0.tgz',
      'neurovariant-sup-darwin-arm64-0.4.0.tgz',
      'neurovariant-sup-0.4.0.tgz',
    ];
    assert.deepEqual(
      result.allTarballs.map((p) => path.basename(p)),
      expectedNames
    );

    // Inspect extracted contents and permissions of every generated tarball
    const inspectRoot = path.join(tmp, 'inspect');
    for (const tgz of result.allTarballs) {
      assert.ok(fs.existsSync(tgz), `Tarball missing: ${tgz}`);
      const unpackDir = path.join(inspectRoot, path.basename(tgz, '.tgz'));
      fs.mkdirSync(unpackDir, { recursive: true });
      execFileSync('tar', ['-xzf', tgz, '-C', unpackDir]);

      const pkgRoot = path.join(unpackDir, 'package');
      const manifest = JSON.parse(fs.readFileSync(path.join(pkgRoot, 'package.json'), 'utf8'));
      assert.equal(manifest.version, '0.4.0');
      assert.equal(manifest.scripts, undefined);
      assert.ok(fs.existsSync(path.join(pkgRoot, 'LICENSE')));

      if (manifest.name === '@neurovariant/sup') {
        assert.ok(fs.existsSync(path.join(pkgRoot, 'README.md')));
        assert.equal(fs.statSync(path.join(pkgRoot, 'bin', 'sup.cjs')).mode & 0o111, 0o111);
        assert.equal(fs.statSync(path.join(pkgRoot, 'bin', 'sup-mcp.cjs')).mode & 0o111, 0o111);
        assert.equal(fs.statSync(path.join(pkgRoot, 'bin', 'launch.cjs')).mode & 0o777, 0o644);
      } else {
        assert.equal(fs.statSync(path.join(pkgRoot, 'bin', 'sup')).mode & 0o111, 0o111);
        assert.equal(fs.statSync(path.join(pkgRoot, 'bin', 'sup-mcp')).mode & 0o111, 0o111);
        if (manifest.os[0] === 'linux') {
          assert.deepEqual(manifest.libc, ['glibc']);
        } else {
          assert.equal('libc' in manifest, false);
        }
      }
    }

    // End-to-end smoke: assemble packed main + host platform tarball into node_modules and execute both bins
    const hostPkg = launch.getPlatformPackage(process.platform, process.arch);
    if (hostPkg) {
      const smokeRoot = path.join(tmp, 'smoke-install', 'node_modules', '@neurovariant');
      const hostShort = hostPkg.split('/')[1];
      fs.mkdirSync(path.join(smokeRoot, 'sup'), { recursive: true });
      fs.mkdirSync(path.join(smokeRoot, hostShort), { recursive: true });

      execFileSync('tar', [
        '-xzf',
        path.join(outDir, 'neurovariant-sup-0.4.0.tgz'),
        '--strip-components=1',
        '-C',
        path.join(smokeRoot, 'sup'),
      ]);
      execFileSync('tar', [
        '-xzf',
        path.join(outDir, build.getExpectedTarballName(hostPkg, '0.4.0')),
        '--strip-components=1',
        '-C',
        path.join(smokeRoot, hostShort),
      ]);

      const supRun = spawnSync(
        process.execPath,
        [path.join(smokeRoot, 'sup', 'bin', 'sup.cjs'), '--version'],
        { encoding: 'utf8' }
      );
      assert.equal(supRun.status, 0);
      assert.match(supRun.stdout, /^sup 0\.4\.0 \(.+\) --version\n$/);

      const mcpRun = spawnSync(
        process.execPath,
        [path.join(smokeRoot, 'sup', 'bin', 'sup-mcp.cjs'), '--version'],
        { encoding: 'utf8' }
      );
      assert.equal(mcpRun.status, 0);
      assert.match(mcpRun.stdout, /^sup-mcp 0\.4\.0 \(.+\) --version\n$/);
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test('buildPackages supports HTTP release download mode and reports HTTP errors', async () => {
  const tmp = makeTempDir('sup-build-http-');
  try {
    const assetsDir = createSyntheticReleaseAssets(tmp, { version: '0.4.0' });
    const outDir = path.join(tmp, 'out');
    const requestedUrls = [];

    const mockFetch = async (url) => {
      requestedUrls.push(url);
      const name = path.basename(url);
      const filePath = path.join(assetsDir, name);
      if (!fs.existsSync(filePath)) {
        return { ok: false, status: 404, arrayBuffer: async () => new ArrayBuffer(0) };
      }
      const data = fs.readFileSync(filePath);
      return {
        ok: true,
        status: 200,
        arrayBuffer: async () => data.buffer.slice(data.byteOffset, data.byteOffset + data.byteLength),
      };
    };

    const result = await build.buildPackages({
      version: '0.4.0',
      outDir,
      repoRoot: REPO_ROOT,
      pkgDir: PKG_DIR,
      fetchImpl: mockFetch,
      packImpl: fakePackImpl,
    });

    assert.equal(result.allTarballs.length, 4);
    assert.deepEqual(requestedUrls, [
      'https://github.com/neurovariant/Superior/releases/download/v0.4.0/SHA256SUMS',
      'https://github.com/neurovariant/Superior/releases/download/v0.4.0/sup-linux-x86_64.tar.gz',
      'https://github.com/neurovariant/Superior/releases/download/v0.4.0/sup-linux-arm64.tar.gz',
      'https://github.com/neurovariant/Superior/releases/download/v0.4.0/sup-macos-arm64.tar.gz',
    ]);

    const failOut = path.join(tmp, 'out-404');
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          outDir: failOut,
          repoRoot: REPO_ROOT,
          pkgDir: PKG_DIR,
          fetchImpl: async () => ({ ok: false, status: 404, arrayBuffer: async () => new ArrayBuffer(0) }),
          packImpl: fakePackImpl,
        }),
      /Download failed \(404\)/
    );
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test('buildPackages rejects checksum mismatches, missing assets, bad output dirs, and invalid tarballs', async () => {
  const tmp = makeTempDir('sup-build-errs-');
  try {
    // 1. Checksum mismatch
    const badSumAssets = createSyntheticReleaseAssets(path.join(tmp, 'badsum'), {
      corruptSumFor: 'sup-linux-arm64.tar.gz',
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: badSumAssets,
          outDir: path.join(tmp, 'out-badsum'),
          packImpl: fakePackImpl,
        }),
      /SHA-256 verification failed for sup-linux-arm64\.tar\.gz/
    );

    // 2. Missing SHA256SUMS entry
    const missingSumAssets = createSyntheticReleaseAssets(path.join(tmp, 'missingsum'), {
      omitSumFor: 'sup-macos-arm64.tar.gz',
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: missingSumAssets,
          outDir: path.join(tmp, 'out-missingsum'),
          packImpl: fakePackImpl,
        }),
      /SHA256SUMS is missing an entry for sup-macos-arm64\.tar\.gz/
    );

    // 3. Non-empty outDir
    const goodAssets = createSyntheticReleaseAssets(path.join(tmp, 'good'));
    const nonEmptyOut = path.join(tmp, 'non-empty');
    fs.mkdirSync(nonEmptyOut, { recursive: true });
    fs.writeFileSync(path.join(nonEmptyOut, 'existing.txt'), 'hi');
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: goodAssets,
          outDir: nonEmptyOut,
          packImpl: fakePackImpl,
        }),
      /Output directory is not empty/
    );

    // 4. outDir is a file
    const fileOut = path.join(tmp, 'file-out');
    fs.writeFileSync(fileOut, 'not a dir');
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: goodAssets,
          outDir: fileOut,
          packImpl: fakePackImpl,
        }),
      /not a directory/
    );

    // 5. Missing assetsDir
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: path.join(tmp, 'does-not-exist'),
          outDir: path.join(tmp, 'out-noassets'),
          packImpl: fakePackImpl,
        }),
      /Release assets directory does not exist/
    );

    // 6. Tarball missing sup-mcp binary
    const missingBinAssets = createSyntheticReleaseAssets(path.join(tmp, 'missingbin'), {
      targetOverrides: { 'linux-x86_64': { supMcp: null } },
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: missingBinAssets,
          outDir: path.join(tmp, 'out-missingbin'),
          packImpl: fakePackImpl,
        }),
      /missing binary "sup-mcp"/
    );

    // 7. Tarball with symlink instead of regular file
    const symlinkAssets = createSyntheticReleaseAssets(path.join(tmp, 'symlink'), {
      targetOverrides: { 'macos-arm64': { sup: 'SYMLINK' } },
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: symlinkAssets,
          outDir: path.join(tmp, 'out-symlink'),
          packImpl: fakePackImpl,
        }),
      /sup is not a regular file/
    );

function makeMinimalTarGz(entryName, bodyText) {
  const body = Buffer.from(bodyText, 'utf8');
  const header = Buffer.alloc(512, 0);
  header.write(entryName, 0, 100, 'utf8');
  header.write('0000755\0', 100, 8, 'ascii');
  header.write('0000000\0', 108, 8, 'ascii');
  header.write('0000000\0', 116, 8, 'ascii');
  header.write(`${body.length.toString(8).padStart(11, '0')}\0`, 124, 12, 'ascii');
  header.write(`${Math.floor(Date.now() / 1000).toString(8).padStart(11, '0')}\0`, 136, 12, 'ascii');
  header.fill(0x20, 148, 156);
  header.write('0', 156, 1, 'ascii');
  header.write('ustar\0', 257, 6, 'ascii');
  header.write('00', 263, 2, 'ascii');
  let chksum = 0;
  for (let i = 0; i < 512; i += 1) chksum += header[i];
  header.write(`${chksum.toString(8).padStart(6, '0')}\0 `, 148, 8, 'ascii');

  const padLen = (512 - (body.length % 512)) % 512;
  const tarBuf = Buffer.concat([header, body, Buffer.alloc(padLen, 0), Buffer.alloc(1024, 0)]);
  return zlib.gzipSync(tarBuf);
}

    // 8. Tarball with 0-byte binary
    const emptyBinAssets = createSyntheticReleaseAssets(path.join(tmp, 'emptybin'), {
      targetOverrides: { 'linux-arm64': { sup: '' } },
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: emptyBinAssets,
          outDir: path.join(tmp, 'out-emptybin'),
          packImpl: fakePackImpl,
        }),
      /sup is empty \(0 bytes\)/
    );

    // 9. Tarball with path traversal entry rejected before extraction
    const traversalAssets = createSyntheticReleaseAssets(path.join(tmp, 'traversal'), {
      targetOverrides: {
        'linux-x86_64': {
          customArchiveBuilder: (archivePath) => {
            fs.writeFileSync(archivePath, makeMinimalTarGz('../escaped.txt', 'nope\n'));
          },
        },
      },
    });
    await assert.rejects(
      () =>
        build.buildPackages({
          version: '0.4.0',
          assetsDir: traversalAssets,
          outDir: path.join(tmp, 'out-traversal'),
          packImpl: fakePackImpl,
        }),
      /path traversal entry/
    );
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test('build.cjs CLI supports --help, reports invalid version cleanly, and packs via flags', () => {
  const buildScript = path.join(PKG_DIR, 'build.cjs');

  const helpRes = spawnSync(process.execPath, [buildScript, '--help'], { encoding: 'utf8' });
  assert.equal(helpRes.status, 0);
  assert.match(helpRes.stdout, /--assets-dir/);
  assert.match(helpRes.stdout, /--out-dir/);

  const badVerRes = spawnSync(process.execPath, [buildScript, 'v0.4.0'], { encoding: 'utf8' });
  assert.equal(badVerRes.status, 1);
  assert.match(badVerRes.stderr, /without a leading "v"/);

  const tmp = makeTempDir('sup-build-cli-');
  try {
    const assetsDir = createSyntheticReleaseAssets(tmp, { version: '0.4.0' });
    const outDir = path.join(tmp, 'cli-out');

    const okRes = spawnSync(
      process.execPath,
      [buildScript, '0.4.0', '--assets-dir', assetsDir, '--out-dir', outDir],
      { encoding: 'utf8' }
    );
    assert.equal(okRes.status, 0, okRes.stderr);
    assert.match(okRes.stdout, /Packed 4 packages/);
    assert.equal(fs.readdirSync(outDir).filter((f) => f.endsWith('.tgz')).length, 4);
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});
