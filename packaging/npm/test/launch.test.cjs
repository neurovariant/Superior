'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const EventEmitter = require('node:events');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawn, spawnSync } = require('node:child_process');

const launch = require('../launch.cjs');
const build = require('../build.cjs');

const PKG_DIR = path.resolve(__dirname, '..');

function makeTempDir(prefix) {
  return fs.realpathSync(fs.mkdtempSync(path.join(os.tmpdir(), prefix)));
}

function createFakeInstalledLayout(baseDir, options = {}) {
  const platform = options.platform || process.platform;
  const arch = options.arch || process.arch;
  const pkgName = launch.getPlatformPackage(platform, arch);
  assert.ok(pkgName, `Unsupported host platform for layout test: ${platform}-${arch}`);

  const mainDir = path.join(baseDir, 'node_modules', '@neurovariant', 'sup');
  const mainBinDir = path.join(mainDir, 'bin');
  fs.mkdirSync(mainBinDir, { recursive: true });
  fs.writeFileSync(
    path.join(mainDir, 'package.json'),
    JSON.stringify({ name: '@neurovariant/sup', version: '0.4.0' }, null, 2)
  );
  fs.copyFileSync(path.join(PKG_DIR, 'launch.cjs'), path.join(mainBinDir, 'launch.cjs'));
  fs.copyFileSync(path.join(PKG_DIR, 'sup.cjs'), path.join(mainBinDir, 'sup.cjs'));
  fs.copyFileSync(path.join(PKG_DIR, 'sup-mcp.cjs'), path.join(mainBinDir, 'sup-mcp.cjs'));
  fs.chmodSync(path.join(mainBinDir, 'sup.cjs'), 0o755);
  fs.chmodSync(path.join(mainBinDir, 'sup-mcp.cjs'), 0o755);

  let platformDir = null;
  if (options.installPlatformPkg !== false) {
    const [, pkgShort] = pkgName.split('/');
    platformDir = options.nested
      ? path.join(mainDir, 'node_modules', '@neurovariant', pkgShort)
      : path.join(baseDir, 'node_modules', '@neurovariant', pkgShort);
    const platBinDir = path.join(platformDir, 'bin');
    fs.mkdirSync(platBinDir, { recursive: true });
    fs.writeFileSync(
      path.join(platformDir, 'package.json'),
      JSON.stringify({ name: pkgName, version: '0.4.0' }, null, 2)
    );

    const bins = options.bins || {
      sup: '#!/bin/sh\nprintf "sup:%s\\n" "$*"\n',
      'sup-mcp': '#!/bin/sh\nprintf "sup-mcp:%s\\n" "$*"\n',
    };
    for (const [binName, script] of Object.entries(bins)) {
      if (script === null) continue;
      const binPath = path.join(platBinDir, binName);
      if (script === 'DIRECTORY') {
        fs.mkdirSync(binPath, { recursive: true });
        fs.chmodSync(binPath, 0o755);
      } else {
        fs.writeFileSync(binPath, script);
        fs.chmodSync(binPath, options.mode !== undefined ? options.mode : 0o755);
      }
    }
  }

  return { mainDir, mainBinDir, platformDir, pkgName };
}

test('platform mapping matches supported targets and rejects unsupported ones', () => {
  assert.equal(launch.getPlatformPackage('linux', 'x64'), '@neurovariant/sup-linux-x64');
  assert.equal(launch.getPlatformPackage('linux', 'arm64'), '@neurovariant/sup-linux-arm64');
  assert.equal(launch.getPlatformPackage('darwin', 'arm64'), '@neurovariant/sup-darwin-arm64');

  const unsupported = [
    ['darwin', 'x64'],
    ['win32', 'x64'],
    ['win32', 'arm64'],
    ['linux', 'arm'],
    ['linux', 'ia32'],
    ['freebsd', 'x64'],
  ];
  for (const [platform, arch] of unsupported) {
    assert.equal(launch.getPlatformPackage(platform, arch), null, `${platform}-${arch} should be unsupported`);
  }
});

test('launch PLATFORM_PACKAGES stays in exact 1-to-1 sync with build TARGETS', () => {
  const fromBuild = Object.fromEntries(
    build.TARGETS.map((t) => [`${t.os}-${t.cpu}`, build.getPlatformPackageName(t)])
  );
  assert.deepEqual(launch.PLATFORM_PACKAGES, fromBuild);
});

test('isMuslLinux detects glibc vs musl cleanly', () => {
  assert.equal(launch.isMuslLinux({ platform: 'darwin' }), false);
  assert.equal(launch.isMuslLinux({ platform: 'win32' }), false);
  assert.equal(
    launch.isMuslLinux({
      platform: 'linux',
      getReport: () => ({ header: { glibcVersionRuntime: '2.35' } }),
    }),
    false
  );
  assert.equal(
    launch.isMuslLinux({
      platform: 'linux',
      getReport: () => ({ header: {} }),
    }),
    true
  );
  assert.equal(
    launch.isMuslLinux({
      platform: 'linux',
      getReport: () => {
        throw new Error('report disabled');
      },
      existsSync: (p) => p === '/etc/alpine-release',
    }),
    true
  );
  assert.equal(
    launch.isMuslLinux({
      platform: 'linux',
      getReport: () => {
        throw new Error('report disabled');
      },
      existsSync: () => false,
    }),
    false
  );
});

test('resolveBinary validates binary name and platform', () => {
  assert.throws(
    () => launch.resolveBinary('supd'),
    (err) => err instanceof launch.LaunchError && err.code === 'INVALID_BINARY'
  );
  assert.throws(
    () => launch.resolveBinary('../sup'),
    (err) => err instanceof launch.LaunchError && err.code === 'INVALID_BINARY'
  );
  assert.throws(
    () => launch.resolveBinary('sup', { platform: 'darwin', arch: 'x64' }),
    (err) =>
      err instanceof launch.LaunchError &&
      err.code === 'UNSUPPORTED_PLATFORM' &&
      err.message.includes('darwin-x64') &&
      err.message.includes('Linux x64 (glibc)')
  );
  assert.throws(
    () => launch.resolveBinary('sup', { platform: 'win32', arch: 'x64' }),
    (err) => err instanceof launch.LaunchError && err.code === 'UNSUPPORTED_PLATFORM' && err.message.includes('win32-x64')
  );
});

test('resolveBinary resolves hoisted and nested platform packages', () => {
  for (const nested of [false, true]) {
    const tmp = makeTempDir('sup-launch-resolve-');
    try {
      const { mainDir, platformDir, pkgName } = createFakeInstalledLayout(tmp, {
        platform: 'linux',
        arch: 'arm64',
        nested,
      });
      const resolvedSup = launch.resolveBinary('sup', {
        platform: 'linux',
        arch: 'arm64',
        searchRoot: mainDir,
      });
      assert.equal(resolvedSup.pkg, pkgName);
      assert.equal(resolvedSup.exe, path.join(platformDir, 'bin', 'sup'));

      const resolvedMcp = launch.resolveBinary('sup-mcp', {
        platform: 'linux',
        arch: 'arm64',
        searchRoot: mainDir,
      });
      assert.equal(resolvedMcp.exe, path.join(platformDir, 'bin', 'sup-mcp'));
    } finally {
      fs.rmSync(tmp, { recursive: true, force: true });
    }
  }
});

test('resolveBinary gives distinct actionable errors for missing pkg, musl, missing bin, directory, and non-executable', () => {
  const tmp = makeTempDir('sup-launch-errs-');
  try {
    const missingLayout = createFakeInstalledLayout(path.join(tmp, 'missing'), {
      platform: 'linux',
      arch: 'x64',
      installPlatformPkg: false,
    });

    assert.throws(
      () =>
        launch.resolveBinary('sup', {
          platform: 'linux',
          arch: 'x64',
          searchRoot: missingLayout.mainDir,
          getReport: () => ({ header: { glibcVersionRuntime: '2.35' } }),
        }),
      (err) =>
        err.code === 'PACKAGE_NOT_FOUND' &&
        err.message.includes('@neurovariant/sup-linux-x64') &&
        err.message.includes('optional dependencies')
    );

    assert.throws(
      () =>
        launch.resolveBinary('sup', {
          platform: 'linux',
          arch: 'x64',
          searchRoot: missingLayout.mainDir,
          getReport: () => ({ header: {} }),
        }),
      (err) =>
        err.code === 'UNSUPPORTED_LIBC' &&
        err.message.includes('musl') &&
        err.message.includes('glibc')
    );

    const noBinLayout = createFakeInstalledLayout(path.join(tmp, 'nobin'), {
      platform: 'darwin',
      arch: 'arm64',
      bins: { sup: '#!/bin/sh\nexit 0\n', 'sup-mcp': null },
    });
    assert.throws(
      () =>
        launch.resolveBinary('sup-mcp', {
          platform: 'darwin',
          arch: 'arm64',
          searchRoot: noBinLayout.mainDir,
        }),
      (err) => err.code === 'BINARY_NOT_FOUND' && err.message.includes('missing binary')
    );

    const dirBinLayout = createFakeInstalledLayout(path.join(tmp, 'dirbin'), {
      platform: 'darwin',
      arch: 'arm64',
      bins: { sup: 'DIRECTORY' },
    });
    assert.throws(
      () =>
        launch.resolveBinary('sup', {
          platform: 'darwin',
          arch: 'arm64',
          searchRoot: dirBinLayout.mainDir,
        }),
      (err) => err.code === 'BINARY_NOT_FOUND' && err.message.includes('regular file')
    );

    const nonExecLayout = createFakeInstalledLayout(path.join(tmp, 'nonexec'), {
      platform: 'darwin',
      arch: 'arm64',
      mode: 0o644,
    });
    assert.throws(
      () =>
        launch.resolveBinary('sup', {
          platform: 'darwin',
          arch: 'arm64',
          searchRoot: nonExecLayout.mainDir,
        }),
      (err) => err.code === 'BINARY_NOT_EXECUTABLE' && err.message.includes('not executable')
    );
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test('launch forwards signals, cleans up listeners, handles exit/signal/error, and reports musl ENOENT', () => {
  const tmp = makeTempDir('sup-launch-mock-');
  try {
    const layout = createFakeInstalledLayout(tmp, {
      platform: 'linux',
      arch: 'x64',
    });

    // 1. Signal forwarding + exit code propagation + listener cleanup
    const fakeProc = new EventEmitter();
    const fakeChild = new EventEmitter();
    fakeChild.exitCode = null;
    fakeChild.signalCode = null;
    const killedWith = [];
    fakeChild.kill = (sig) => {
      killedWith.push(sig);
    };

    const stderrChunks = [];
    let exitCode = null;
    let spawnCall = null;

    launch('sup', {
      platform: 'linux',
      arch: 'x64',
      searchRoot: layout.mainDir,
      args: ['-n', 'BlobStore', '.'],
      processObj: fakeProc,
      stderr: { write: (s) => stderrChunks.push(s) },
      exit: (c) => {
        exitCode = c;
      },
      spawn: (exe, args, opts) => {
        spawnCall = { exe, args, opts };
        return fakeChild;
      },
    });

    assert.equal(spawnCall.exe, path.join(layout.platformDir, 'bin', 'sup'));
    assert.deepEqual(spawnCall.args, ['-n', 'BlobStore', '.']);
    assert.deepEqual(spawnCall.opts, { stdio: 'inherit' });

    fakeProc.emit('SIGINT');
    fakeProc.emit('SIGTERM');
    assert.deepEqual(killedWith, ['SIGINT', 'SIGTERM']);

    fakeChild.emit('exit', 2, null);
    assert.equal(exitCode, 2);
    assert.equal(stderrChunks.join(''), '');
    for (const sig of launch.FORWARDED_SIGNALS) {
      assert.equal(fakeProc.listenerCount(sig), 0, `listener for ${sig} must be removed on exit`);
    }

    // 2. Child killed by signal re-raises signal on self
    const fakeProc2 = new EventEmitter();
    const fakeChild2 = new EventEmitter();
    fakeChild2.exitCode = null;
    fakeChild2.signalCode = null;
    fakeChild2.kill = () => {};
    let selfKilledWith = null;

    launch('sup-mcp', {
      platform: 'linux',
      arch: 'x64',
      searchRoot: layout.mainDir,
      args: [],
      processObj: fakeProc2,
      stderr: { write: () => {} },
      exit: () => {
        throw new Error('exit should not be called when signal is re-raised');
      },
      killSelf: (sig) => {
        selfKilledWith = sig;
      },
      spawn: () => fakeChild2,
    });
    fakeChild2.emit('exit', null, 'SIGTERM');
    assert.equal(selfKilledWith, 'SIGTERM');

    // 3. Spawn ENOENT on Linux musl reports musl/glibc incompatibility
    const fakeProc3 = new EventEmitter();
    const fakeChild3 = new EventEmitter();
    fakeChild3.exitCode = null;
    fakeChild3.signalCode = null;
    fakeChild3.kill = () => {};
    const muslStderr = [];
    let muslExit = null;

    launch('sup', {
      platform: 'linux',
      arch: 'x64',
      searchRoot: layout.mainDir,
      args: [],
      processObj: fakeProc3,
      getReport: () => ({ header: {} }),
      stderr: { write: (s) => muslStderr.push(s) },
      exit: (c) => {
        muslExit = c;
      },
      spawn: () => fakeChild3,
    });
    const enoent = Object.assign(new Error('spawn ENOENT'), { code: 'ENOENT' });
    fakeChild3.emit('error', enoent);
    assert.equal(muslExit, 1);
    assert.match(muslStderr.join(''), /musl.*glibc/i);
    for (const sig of launch.FORWARDED_SIGNALS) {
      assert.equal(fakeProc3.listenerCount(sig), 0);
    }
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});

test('sup.cjs and sup-mcp.cjs execute end-to-end, preserve exit codes, keep stdout clean, and forward SIGTERM', async (t) => {
  if (!launch.getPlatformPackage(process.platform, process.arch)) {
    t.skip(`Host ${process.platform}-${process.arch} is not a supported runtime target`);
    return;
  }

  const tmp = makeTempDir('sup-launch-e2e-');
  try {
    const layout = createFakeInstalledLayout(tmp, {
      bins: {
        sup: [
          '#!/bin/sh',
          'if [ "$1" = "--exit-code" ]; then exit "$2"; fi',
          'if [ "$1" = "--wait-sigterm" ]; then',
          '  trap "printf caught-term >&2; exit 0" TERM',
          '  printf ready\\n',
          '  while true; do sleep 1; done',
          'fi',
          'printf "SUP_ARGS:%s\\n" "$*"',
        ].join('\n'),
        'sup-mcp': '#!/bin/sh\nprintf \'{"jsonrpc":"2.0","id":1,"result":{"args":"%s"}}\\n\' "$*"\n',
      },
    });

    const supRes = spawnSync(process.execPath, [path.join(layout.mainBinDir, 'sup.cjs'), '-n', 'hello world'], {
      encoding: 'utf8',
    });
    assert.equal(supRes.status, 0);
    assert.equal(supRes.stdout, 'SUP_ARGS:-n hello world\n');
    assert.equal(supRes.stderr, '');

    const mcpRes = spawnSync(process.execPath, [path.join(layout.mainBinDir, 'sup-mcp.cjs'), '--allow-any'], {
      encoding: 'utf8',
    });
    assert.equal(mcpRes.status, 0);
    assert.deepEqual(JSON.parse(mcpRes.stdout), {
      jsonrpc: '2.0',
      id: 1,
      result: { args: '--allow-any' },
    });
    assert.equal(mcpRes.stderr, '');

    for (const code of [1, 2, 42]) {
      const rcRes = spawnSync(
        process.execPath,
        [path.join(layout.mainBinDir, 'sup.cjs'), '--exit-code', String(code)],
        { encoding: 'utf8' }
      );
      assert.equal(rcRes.status, code);
      assert.equal(rcRes.stdout, '');
    }

    // Missing optional dep writes strictly to stderr and leaves stdout empty
    const missingDir = makeTempDir('sup-launch-missing-e2e-');
    try {
      const missingLayout = createFakeInstalledLayout(missingDir, { installPlatformPkg: false });
      const missRes = spawnSync(process.execPath, [path.join(missingLayout.mainBinDir, 'sup.cjs'), '--version'], {
        encoding: 'utf8',
      });
      assert.equal(missRes.status, 1);
      assert.equal(missRes.stdout, '');
      assert.match(missRes.stderr, /@neurovariant\/sup-/);
    } finally {
      fs.rmSync(missingDir, { recursive: true, force: true });
    }

    // Forward SIGTERM to child process
    const sigChild = spawn(process.execPath, [path.join(layout.mainBinDir, 'sup.cjs'), '--wait-sigterm'], {
      stdio: ['ignore', 'pipe', 'pipe'],
    });
    let stderrBuf = '';
    sigChild.stderr.on('data', (d) => {
      stderrBuf += d.toString('utf8');
    });

    await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('Timed out waiting for child ready')), 5000);
      sigChild.stdout.on('data', (chunk) => {
        if (chunk.toString('utf8').includes('ready')) {
          clearTimeout(timer);
          sigChild.kill('SIGTERM');
          resolve();
        }
      });
      sigChild.on('error', (e) => {
        clearTimeout(timer);
        reject(e);
      });
    });

    const [exitStatus] = await new Promise((resolve, reject) => {
      const timer = setTimeout(() => reject(new Error('Timed out waiting for SIGTERM exit')), 5000);
      sigChild.on('exit', (code, signal) => {
        clearTimeout(timer);
        resolve([code, signal]);
      });
    });
    assert.equal(exitStatus, 0);
    assert.equal(stderrBuf, 'caught-term');
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
});
