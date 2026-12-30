#!/usr/bin/env node
'use strict';

// Builds @neurovariant/sup npm packages from a GitHub release or local release assets.

const fs = require('fs');
const os = require('os');
const path = require('path');
const crypto = require('crypto');
const { execFileSync } = require('child_process');

const PACKAGE_SCOPE = '@neurovariant';
const MAIN_PACKAGE_NAME = `${PACKAGE_SCOPE}/sup`;
const REPO_URL = 'git+https://github.com/neurovariant/Superior.git';
const HOMEPAGE_URL = 'https://github.com/neurovariant/Superior#readme';
const BUGS_URL = 'https://github.com/neurovariant/Superior/issues';
const RELEASE_BASE_URL = 'https://github.com/neurovariant/Superior/releases/download';

const BINARIES = Object.freeze(['sup', 'sup-mcp']);
const SEMVER_RE = /^\d+\.\d+\.\d+(?:-[0-9A-Za-z.-]+)?$/;

const TARGETS = Object.freeze([
  Object.freeze({ target: 'linux-x86_64', os: 'linux', cpu: 'x64', libc: Object.freeze(['glibc']) }),
  Object.freeze({ target: 'linux-arm64', os: 'linux', cpu: 'arm64', libc: Object.freeze(['glibc']) }),
  Object.freeze({ target: 'macos-arm64', os: 'darwin', cpu: 'arm64' }),
]);

const USAGE = [
  'Usage:',
  '  node packaging/npm/build.cjs <version> [--assets-dir <dir>] [--out-dir <dir>]',
  '  node packaging/npm/build.cjs <version> [release-assets-dir] [output-dir]',
  '',
  'Options:',
  '  --version <ver>      Release version without leading "v" (for example, 0.3.4)',
  '  --assets-dir <dir>   Local directory containing sup-*.tar.gz and SHA256SUMS',
  '                       (alias: --local-dir; omit to download from GitHub Releases)',
  '  --out-dir <dir>      Empty or non-existent directory for output .tgz tarballs',
  '                       (aliases: --output-dir, -o; omit to create a temp directory)',
  '  -h, --help           Show this help text',
].join('\n');

function validateVersion(version) {
  if (!version || typeof version !== 'string') {
    throw new Error(`Missing release version.\n\n${USAGE}`);
  }
  if (/^v\d/.test(version)) {
    throw new Error(`Invalid version "${version}": pass semver without a leading "v" (for example, "${version.slice(1)}").`);
  }
  if (!SEMVER_RE.test(version)) {
    throw new Error(`Invalid semver version "${version}". Expected format like 0.3.4 or 0.3.4-rc.1.`);
  }
  return version;
}

function parseArgs(argv) {
  let version = null;
  let assetsDir = null;
  let outDir = null;
  let help = false;
  const positionals = [];

  for (let i = 0; i < argv.length; i += 1) {
    const arg = argv[i];
    if (arg === '-h' || arg === '--help') {
      help = true;
      continue;
    }

    const readFlagValue = (flagName) => {
      if (i + 1 >= argv.length) {
        throw new Error(`Missing value for ${flagName}.\n\n${USAGE}`);
      }
      i += 1;
      return argv[i];
    };

    if (arg === '--version') {
      if (version !== null) throw new Error('Duplicate --version option.');
      version = readFlagValue('--version');
    } else if (arg.startsWith('--version=')) {
      if (version !== null) throw new Error('Duplicate --version option.');
      version = arg.slice('--version='.length);
    } else if (arg === '--assets-dir' || arg === '--local-dir') {
      if (assetsDir !== null) throw new Error('Duplicate --assets-dir option.');
      assetsDir = readFlagValue(arg);
    } else if (arg.startsWith('--assets-dir=') || arg.startsWith('--local-dir=')) {
      if (assetsDir !== null) throw new Error('Duplicate --assets-dir option.');
      assetsDir = arg.slice(arg.indexOf('=') + 1);
    } else if (arg === '--out-dir' || arg === '--output-dir' || arg === '-o') {
      if (outDir !== null) throw new Error('Duplicate --out-dir option.');
      outDir = readFlagValue(arg);
    } else if (arg.startsWith('--out-dir=') || arg.startsWith('--output-dir=')) {
      if (outDir !== null) throw new Error('Duplicate --out-dir option.');
      outDir = arg.slice(arg.indexOf('=') + 1);
    } else if (arg.startsWith('-')) {
      throw new Error(`Unknown option: ${arg}\n\n${USAGE}`);
    } else {
      positionals.push(arg);
    }
  }

  if (help) {
    return { help: true, version: null, assetsDir: null, outDir: null };
  }

  let posIndex = 0;
  if (version === null && posIndex < positionals.length) {
    version = positionals[posIndex++];
  }
  if (assetsDir === null && posIndex < positionals.length) {
    const val = positionals[posIndex++];
    assetsDir = val === '' ? null : val;
  }
  if (outDir === null && posIndex < positionals.length) {
    const val = positionals[posIndex++];
    outDir = val === '' ? null : val;
  }
  if (posIndex < positionals.length) {
    throw new Error(`Unexpected extra argument: ${positionals[posIndex]}\n\n${USAGE}`);
  }

  validateVersion(version);

  if (assetsDir === '') assetsDir = null;
  if (outDir === '') outDir = null;

  return { help: false, version, assetsDir, outDir };
}

function parseSha256Sums(content) {
  const sums = new Map();
  const lines = String(content).split(/\r?\n/);
  for (let idx = 0; idx < lines.length; idx += 1) {
    const line = lines[idx].trim();
    if (!line) continue;
    const match = line.match(/^([a-fA-F0-9]{64})\s+\*?(.+)$/);
    if (!match) {
      throw new Error(`Malformed SHA256SUMS line ${idx + 1}: "${line}"`);
    }
    const digest = match[1].toLowerCase();
    const filename = match[2].trim().replace(/^\.\//, '');
    if (!filename) {
      throw new Error(`Malformed SHA256SUMS line ${idx + 1}: missing filename`);
    }
    if (sums.has(filename) && sums.get(filename) !== digest) {
      throw new Error(`Conflicting SHA256SUMS entries for ${filename}`);
    }
    sums.set(filename, digest);
  }
  if (sums.size === 0) {
    throw new Error('SHA256SUMS is empty or contains no valid entries');
  }
  return sums;
}

function assertSafeTarEntries(entries, archiveName) {
  for (const rawEntry of entries) {
    const entry = rawEntry.trim();
    if (!entry) continue;
    const normalized = entry.replace(/\\/g, '/');
    if (normalized.startsWith('/') || normalized.includes('\0')) {
      throw new Error(`${archiveName}: unsafe archive path "${entry}"`);
    }
    const segments = normalized.split('/');
    if (segments.includes('..')) {
      throw new Error(`${archiveName}: path traversal entry "${entry}"`);
    }
  }
}

function commonManifestFields(version) {
  return {
    version,
    license: 'MIT',
    repository: {
      type: 'git',
      url: REPO_URL,
      directory: 'packaging/npm',
    },
    homepage: HOMEPAGE_URL,
    bugs: {
      url: BUGS_URL,
    },
    publishConfig: {
      access: 'public',
    },
  };
}

function getPlatformPackageName(targetInfo) {
  return `${PACKAGE_SCOPE}/sup-${targetInfo.os}-${targetInfo.cpu}`;
}

function getExpectedTarballName(pkgName, version) {
  const slug = pkgName.replace(/^@/, '').replace(/\//g, '-');
  return `${slug}-${version}.tgz`;
}

function buildPlatformManifest(targetInfo, version) {
  const manifest = {
    name: getPlatformPackageName(targetInfo),
    ...commonManifestFields(version),
    description: `Native sup and sup-mcp binaries for ${targetInfo.target}`,
    os: [targetInfo.os],
    cpu: [targetInfo.cpu],
  };
  if (targetInfo.libc && targetInfo.libc.length > 0) {
    manifest.libc = [...targetInfo.libc];
  }
  manifest.files = ['bin/', 'LICENSE'];
  return manifest;
}

function buildMainManifest(version, optionalDependencies) {
  return {
    name: MAIN_PACKAGE_NAME,
    ...commonManifestFields(version),
    description: 'Fast local code search CLI and MCP server for developers and AI coding agents',
    keywords: ['grep', 'code-search', 'mcp', 'cli'],
    os: ['linux', 'darwin'],
    cpu: ['x64', 'arm64'],
    engines: { node: '>=18' },
    bin: {
      sup: 'bin/sup.cjs',
      'sup-mcp': 'bin/sup-mcp.cjs',
    },
    files: ['bin/', 'LICENSE', 'README.md'],
    optionalDependencies: { ...optionalDependencies },
  };
}

function verifyExtractedBinary(srcPath, archiveName, binName) {
  let st;
  try {
    st = fs.lstatSync(srcPath);
  } catch (err) {
    throw new Error(`${archiveName}: missing binary "${binName}" at ${srcPath}`);
  }
  if (!st.isFile()) {
    throw new Error(`${archiveName}: ${binName} is not a regular file`);
  }
  if (st.size === 0) {
    throw new Error(`${archiveName}: ${binName} is empty (0 bytes)`);
  }
}

async function defaultFetchAsset(url, fetchImpl) {
  const headers = { 'User-Agent': 'superior-npm-packager' };
  if (process.env.GITHUB_TOKEN) {
    headers.Authorization = `Bearer ${process.env.GITHUB_TOKEN}`;
  }
  const res = await fetchImpl(url, { headers });
  if (!res.ok) {
    throw new Error(`Download failed (${res.status}): ${url}`);
  }
  return Buffer.from(await res.arrayBuffer());
}

function defaultPack(dir, outDir) {
  const stdout = execFileSync(
    'npm',
    ['pack', '--ignore-scripts', '--pack-destination', outDir, dir],
    { encoding: 'utf8', stdio: ['ignore', 'pipe', 'inherit'] }
  );
  const lines = stdout.trim().split(/\r?\n/).filter(Boolean);
  const filename = lines[lines.length - 1];
  return path.join(outDir, filename);
}

async function buildPackages(options) {
  const version = validateVersion(options && options.version);
  const repoRoot = path.resolve((options && options.repoRoot) || path.resolve(__dirname, '../..'));
  const pkgDir = path.resolve((options && options.pkgDir) || __dirname);
  const assetsDir = options && options.assetsDir ? path.resolve(options.assetsDir) : null;
  const fetchImpl = (options && options.fetchImpl) || globalThis.fetch;
  const packImpl = (options && options.packImpl) || defaultPack;
  const releaseBaseUrl = ((options && options.releaseBaseUrl) || RELEASE_BASE_URL).replace(/\/$/, '');

  if (assetsDir) {
    let st;
    try {
      st = fs.statSync(assetsDir);
    } catch {
      throw new Error(`Release assets directory does not exist: ${assetsDir}`);
    }
    if (!st.isDirectory()) {
      throw new Error(`Release assets path is not a directory: ${assetsDir}`);
    }
  } else if (typeof fetchImpl !== 'function') {
    throw new Error('Global fetch is unavailable; Node.js >= 18 is required to download release assets.');
  }

  const licensePath = path.join(repoRoot, 'LICENSE');
  if (!fs.existsSync(licensePath)) {
    throw new Error(`Missing LICENSE file at ${licensePath}`);
  }
  const requiredPkgFiles = ['README.md', 'launch.cjs', 'sup.cjs', 'sup-mcp.cjs'];
  for (const f of requiredPkgFiles) {
    const fp = path.join(pkgDir, f);
    if (!fs.existsSync(fp)) {
      throw new Error(`Missing packaging file: ${fp}`);
    }
  }

  let outDir;
  if (options && options.outDir) {
    outDir = path.resolve(options.outDir);
    if (fs.existsSync(outDir)) {
      if (!fs.statSync(outDir).isDirectory()) {
        throw new Error(`Output path exists and is not a directory: ${outDir}`);
      }
      if (fs.readdirSync(outDir).length > 0) {
        throw new Error(`Output directory is not empty: ${outDir}`);
      }
    } else {
      fs.mkdirSync(outDir, { recursive: true });
    }
  } else {
    outDir = fs.mkdtempSync(path.join(os.tmpdir(), 'sup-npm-'));
  }

  const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'sup-npm-stage-'));
  try {
    async function loadAsset(name) {
      if (assetsDir) {
        const localPath = path.join(assetsDir, name);
        if (!fs.existsSync(localPath)) {
          throw new Error(`Missing required release asset: ${localPath}`);
        }
        return fs.readFileSync(localPath);
      }
      const url = `${releaseBaseUrl}/v${version}/${name}`;
      return defaultFetchAsset(url, fetchImpl);
    }

    const sums = parseSha256Sums((await loadAsset('SHA256SUMS')).toString('utf8'));

    function writePackage(dir, manifest) {
      fs.mkdirSync(dir, { recursive: true });
      fs.writeFileSync(path.join(dir, 'package.json'), `${JSON.stringify(manifest, null, 2)}\n`);
      fs.copyFileSync(licensePath, path.join(dir, 'LICENSE'));
    }

    const platformSpecs = [];
    const optionalDependencies = {};

    for (const targetInfo of TARGETS) {
      const archiveName = `sup-${targetInfo.target}.tar.gz`;
      const data = await loadAsset(archiveName);
      if (!sums.has(archiveName)) {
        throw new Error(`SHA256SUMS is missing an entry for ${archiveName}`);
      }
      const expected = sums.get(archiveName);
      const actual = crypto.createHash('sha256').update(data).digest('hex');
      if (expected !== actual) {
        throw new Error(`SHA-256 verification failed for ${archiveName}: expected ${expected}, got ${actual}`);
      }

      const archivePath = path.join(tmp, archiveName);
      fs.writeFileSync(archivePath, data);

      const listOutput = execFileSync('tar', ['-tzf', archivePath], { encoding: 'utf8' });
      assertSafeTarEntries(listOutput.split(/\r?\n/), archiveName);

      const extractDir = path.join(tmp, `extract-${targetInfo.target}`);
      fs.mkdirSync(extractDir, { recursive: true });
      execFileSync('tar', ['-xzf', archivePath, '-C', extractDir]);

      const pkgName = getPlatformPackageName(targetInfo);
      const dir = path.join(tmp, `pkg-${targetInfo.target}`);
      fs.mkdirSync(path.join(dir, 'bin'), { recursive: true });

      for (const bin of BINARIES) {
        const src = path.join(extractDir, `sup-${targetInfo.target}`, bin);
        verifyExtractedBinary(src, archiveName, bin);
        const dest = path.join(dir, 'bin', bin);
        fs.copyFileSync(src, dest);
        fs.chmodSync(dest, 0o755);
      }

      const manifest = buildPlatformManifest(targetInfo, version);
      writePackage(dir, manifest);
      platformSpecs.push({ dir, name: pkgName, manifest });
      optionalDependencies[pkgName] = version;
    }

    const mainDir = path.join(tmp, 'pkg-main');
    fs.mkdirSync(path.join(mainDir, 'bin'), { recursive: true });
    const mainBinFiles = [
      { name: 'launch.cjs', mode: 0o644 },
      { name: 'sup.cjs', mode: 0o755 },
      { name: 'sup-mcp.cjs', mode: 0o755 },
    ];
    for (const file of mainBinFiles) {
      const dest = path.join(mainDir, 'bin', file.name);
      fs.copyFileSync(path.join(pkgDir, file.name), dest);
      fs.chmodSync(dest, file.mode);
    }
    fs.copyFileSync(path.join(pkgDir, 'README.md'), path.join(mainDir, 'README.md'));
    const mainManifest = buildMainManifest(version, optionalDependencies);
    writePackage(mainDir, mainManifest);

    const platformTarballs = [];
    for (const spec of platformSpecs) {
      const packed = packImpl(spec.dir, outDir, spec.manifest);
      const expectedName = getExpectedTarballName(spec.name, version);
      if (path.basename(packed) !== expectedName) {
        throw new Error(`Unexpected tarball name for ${spec.name}: expected ${expectedName}, got ${path.basename(packed)}`);
      }
      platformTarballs.push(packed);
    }

    const mainTarball = packImpl(mainDir, outDir, mainManifest);
    const expectedMainName = getExpectedTarballName(MAIN_PACKAGE_NAME, version);
    if (path.basename(mainTarball) !== expectedMainName) {
      throw new Error(`Unexpected tarball name for ${MAIN_PACKAGE_NAME}: expected ${expectedMainName}, got ${path.basename(mainTarball)}`);
    }

    return {
      version,
      outDir,
      tarballs: {
        platform: platformTarballs,
        main: mainTarball,
      },
      allTarballs: [...platformTarballs, mainTarball],
    };
  } finally {
    fs.rmSync(tmp, { recursive: true, force: true });
  }
}

async function main(argv = process.argv.slice(2)) {
  const parsed = parseArgs(argv);
  if (parsed.help) {
    console.log(USAGE);
    return null;
  }
  const result = await buildPackages({
    version: parsed.version,
    assetsDir: parsed.assetsDir,
    outDir: parsed.outDir,
  });
  for (const tgz of result.allTarballs) {
    console.log(tgz);
  }
  console.log(`Packed ${result.allTarballs.length} packages in ${result.outDir}`);
  return result;
}

if (require.main === module) {
  main().catch((err) => {
    console.error(err.message);
    process.exit(1);
  });
}

module.exports = {
  PACKAGE_SCOPE,
  MAIN_PACKAGE_NAME,
  BINARIES,
  SEMVER_RE,
  TARGETS,
  USAGE,
  validateVersion,
  parseArgs,
  parseSha256Sums,
  assertSafeTarEntries,
  getPlatformPackageName,
  getExpectedTarballName,
  buildPlatformManifest,
  buildMainManifest,
  buildPackages,
  main,
};
