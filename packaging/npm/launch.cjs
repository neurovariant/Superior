'use strict';

const fs = require('fs');
const path = require('path');
const { spawn } = require('child_process');

const MAIN_PACKAGE = '@neurovariant/sup';
const ALLOWED_BINS = Object.freeze(['sup', 'sup-mcp']);
const FORWARDED_SIGNALS = Object.freeze(['SIGINT', 'SIGTERM', 'SIGHUP']);

const PLATFORM_PACKAGES = Object.freeze({
  'linux-x64': '@neurovariant/sup-linux-x64',
  'linux-arm64': '@neurovariant/sup-linux-arm64',
  'darwin-arm64': '@neurovariant/sup-darwin-arm64',
});

class LaunchError extends Error {
  constructor(code, message, cause) {
    super(message);
    this.name = 'LaunchError';
    this.code = code;
    if (cause !== undefined) {
      this.cause = cause;
    }
  }
}

function getPlatformPackage(platform = process.platform, arch = process.arch) {
  return PLATFORM_PACKAGES[`${platform}-${arch}`] || null;
}

function isMuslLinux(options = {}) {
  const platform = options.platform !== undefined ? options.platform : process.platform;
  if (platform !== 'linux') return false;

  if (typeof options.detectLibc === 'function') {
    return options.detectLibc() === 'musl';
  }

  try {
    const getReport =
      options.getReport ||
      (process.report && typeof process.report.getReport === 'function'
        ? () => process.report.getReport()
        : null);
    if (getReport) {
      const report = getReport();
      const glibc = report && report.header && report.header.glibcVersionRuntime;
      return !glibc;
    }
  } catch {
    // Fall through to filesystem probe if process.report is unavailable.
  }

  try {
    const existsSync = options.existsSync || fs.existsSync;
    return Boolean(existsSync('/etc/alpine-release'));
  } catch {
    return false;
  }
}

function formatUnsupportedPlatformError(platform, arch) {
  return (
    `sup: unsupported platform ${platform}-${arch}. ` +
    'Prebuilt npm binaries support Linux x64 (glibc), Linux arm64 (glibc), and Apple Silicon macOS (darwin-arm64). ' +
    'Build from source or use Docker: https://github.com/neurovariant/Superior#build-from-source'
  );
}

function formatMuslUnsupportedError(platform, arch) {
  return (
    `sup: Linux musl (${platform}-${arch}, such as Alpine) is not supported by prebuilt npm binaries because glibc is required. ` +
    'Build from source or use Docker: https://github.com/neurovariant/Superior#build-from-source'
  );
}

function resolveBinary(bin, options = {}) {
  if (!ALLOWED_BINS.includes(bin)) {
    throw new LaunchError(
      'INVALID_BINARY',
      `sup: invalid binary "${String(bin)}". Expected one of: ${ALLOWED_BINS.join(', ')}.`
    );
  }

  const platform = options.platform !== undefined ? options.platform : process.platform;
  const arch = options.arch !== undefined ? options.arch : process.arch;
  const pkg = getPlatformPackage(platform, arch);
  if (!pkg) {
    throw new LaunchError(
      'UNSUPPORTED_PLATFORM',
      formatUnsupportedPlatformError(platform, arch)
    );
  }

  const searchRoot = options.searchRoot || path.resolve(__dirname, '..');
  const resolveFn = options.resolve || require.resolve;
  const statSync = options.statSync || fs.statSync;
  const accessSync = options.accessSync || fs.accessSync;

  let manifestPath;
  try {
    manifestPath = resolveFn(`${pkg}/package.json`, { paths: [searchRoot] });
  } catch (err) {
    if (isMuslLinux({ platform, detectLibc: options.detectLibc, getReport: options.getReport, existsSync: options.existsSync })) {
      throw new LaunchError(
        'UNSUPPORTED_LIBC',
        formatMuslUnsupportedError(platform, arch),
        err
      );
    }
    throw new LaunchError(
      'PACKAGE_NOT_FOUND',
      `sup: cannot resolve ${pkg}: ${err.message}. Reinstall ${MAIN_PACKAGE} with optional dependencies enabled (without --no-optional or --omit=optional).`,
      err
    );
  }

  const exe = path.join(path.dirname(manifestPath), 'bin', bin);

  let st;
  try {
    st = statSync(exe);
  } catch (err) {
    throw new LaunchError(
      'BINARY_NOT_FOUND',
      `sup: missing binary ${exe} in ${pkg}: ${err.message}. Reinstall ${MAIN_PACKAGE}.`,
      err
    );
  }

  if (!st.isFile()) {
    throw new LaunchError(
      'BINARY_NOT_FOUND',
      `sup: expected regular file at ${exe} in ${pkg}. Reinstall ${MAIN_PACKAGE}.`
    );
  }

  try {
    accessSync(exe, fs.constants.X_OK);
  } catch (err) {
    throw new LaunchError(
      'BINARY_NOT_EXECUTABLE',
      `sup: binary ${exe} in ${pkg} is not executable: ${err.message}. Check file permissions or reinstall ${MAIN_PACKAGE}.`,
      err
    );
  }

  return { pkg, exe };
}

function launch(bin, options = {}) {
  const stderr = options.stderr || process.stderr;
  const exit = options.exit || ((code) => process.exit(code));
  const killSelf = options.killSelf || ((sig) => process.kill(process.pid, sig));
  const spawnFn = options.spawn || spawn;
  const args = options.args !== undefined ? options.args : process.argv.slice(2);
  const proc = options.processObj || process;
  const platform = options.platform !== undefined ? options.platform : process.platform;
  const arch = options.arch !== undefined ? options.arch : process.arch;

  let resolved;
  try {
    resolved = resolveBinary(bin, options);
  } catch (err) {
    stderr.write(`${err.message}\n`);
    exit(1);
    return null;
  }

  const { exe } = resolved;
  const child = spawnFn(exe, args, { stdio: 'inherit' });

  const signalHandlers = new Map();
  const cleanupSignals = () => {
    for (const [sig, handler] of signalHandlers.entries()) {
      proc.removeListener(sig, handler);
    }
    signalHandlers.clear();
  };

  for (const sig of FORWARDED_SIGNALS) {
    const handler = () => {
      if (child.exitCode === null && child.signalCode === null) {
        try {
          child.kill(sig);
        } catch {
          // Child may have exited concurrently.
        }
      }
    };
    signalHandlers.set(sig, handler);
    proc.on(sig, handler);
  }

  let finished = false;

  child.on('error', (err) => {
    if (finished) return;
    finished = true;
    cleanupSignals();
    if (
      err &&
      err.code === 'ENOENT' &&
      isMuslLinux({ platform, detectLibc: options.detectLibc, getReport: options.getReport, existsSync: options.existsSync })
    ) {
      stderr.write(`${formatMuslUnsupportedError(platform, arch)}\n`);
    } else {
      stderr.write(`sup: failed to start ${exe}: ${err.message}\n`);
    }
    exit(1);
  });

  child.on('exit', (code, signal) => {
    if (finished) return;
    finished = true;
    cleanupSignals();
    if (signal) {
      try {
        killSelf(signal);
      } catch {
        exit(1);
      }
    } else {
      exit(code === null ? 1 : code);
    }
  });

  return child;
}

launch.MAIN_PACKAGE = MAIN_PACKAGE;
launch.ALLOWED_BINS = ALLOWED_BINS;
launch.FORWARDED_SIGNALS = FORWARDED_SIGNALS;
launch.PLATFORM_PACKAGES = PLATFORM_PACKAGES;
launch.LaunchError = LaunchError;
launch.getPlatformPackage = getPlatformPackage;
launch.isMuslLinux = isMuslLinux;
launch.formatUnsupportedPlatformError = formatUnsupportedPlatformError;
launch.formatMuslUnsupportedError = formatMuslUnsupportedError;
launch.resolveBinary = resolveBinary;
launch.launch = launch;

module.exports = launch;
