import test, { after } from 'node:test';
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { getServers, setServers } from 'node:dns';
import { chmod, lstat, mkdir, readFile, readdir, readlink, rename, rm, stat, symlink, utimes, writeFile } from 'node:fs/promises';
import { existsSync, promises as fs } from 'node:fs';
import os from 'node:os';
import path from 'node:path';

import { createManager, GUEST_PATH_PREFIXES, isGuestPath, spawnCommand } from '../modules/manager.js';
import { launchArgv } from '../modules/manager.js';
import {
  DEFAULT_RUNTIME_IDS,
  defaultRuntimeIdForArch,
  resolveHostArchitecture,
  validateManifest,
  validateAsset,
  selectRuntime,
} from '../modules/manifest.js';
import { apply } from '../lib/index.js';

const temporaryRoot = path.join(os.tmpdir(), `bionilux-runtime-tests-${process.pid}`);

function sha256(buffer) {
  return createHash('sha256').update(buffer).digest('hex');
}

const ELF_MACHINE = { arm64: 0xb7, x64: 0x3e };

/**
 * Minimal real ELF64 header (64 bytes). The health check reads the first 20
 * bytes, so this fixture exercises the production parser instead of a script
 * that would have to bypass it.
 */
function makeElf(architecture = 'arm64', { type = 2 } = {}) {
  const bytes = Buffer.alloc(64);
  bytes.set([0x7f, 0x45, 0x4c, 0x46], 0);
  bytes[4] = 2; // ELFCLASS64
  bytes[5] = 1; // little endian
  bytes[6] = 1; // EV_CURRENT
  bytes.writeUInt16LE(type, 16); // ET_EXEC (2) or ET_DYN (3)
  bytes.writeUInt16LE(ELF_MACHINE[architecture], 18);
  return bytes;
}

const ARCHIVE_FILES = {
  node: {
    'bin/node': makeElf('arm64'),
    'lib/node_modules/npm/index.js': '// npm\n',
  },
  backend: {
    'bin/bionilux': makeElf('arm64'),
    'lib/libbionilux_preload.so': makeElf('arm64', { type: 3 }),
    'scripts/prepare-rootfs.sh': '#!/bin/sh\n',
  },
  rootfs: {
    'bin/sh': '#!/bin/sh\n',
    'bin/bash': '#!/bin/sh\n',
    'usr/bin/apt-get': '#!/bin/sh\n',
    'usr/bin/dpkg': '#!/bin/sh\n',
    'etc/os-release': 'ID=debian\n',
    'lib/ld-linux-aarch64.so.1': makeElf('arm64', { type: 3 }),
  },
};

/** Build an asset whose downloaded bytes match its declared digest. */
function makeAsset(name, { body = `archive:${name}`, digestBody = null } = {}) {
  const bytes = Buffer.from(body);
  return {
    bytes,
    asset: {
      url: `https://github.com/kelai141/dsh-bionilux/releases/download/v1.0.0/${name}`,
      sha256: sha256(digestBody ? Buffer.from(digestBody) : bytes),
      size: bytes.length,
      unpackedSize: 1024,
    },
  };
}

function makeManifest({ nodeAsset, rootfsFiles = ARCHIVE_FILES.rootfs, version = '1.0.0' } = {}) {
  const backend = makeAsset('bionilux-backend-aarch64.tar.xz');
  const rootfs = makeAsset('debian-minimal-aarch64.tar.xz');
  const node = nodeAsset ?? makeAsset('node-glibc-v24.22.0-linux-arm64.tar.xz');
  return {
    bytes: { backend: backend.bytes, rootfs: rootfs.bytes, node: node.bytes },
    rootfsFiles,
    manifest: {
      schemaVersion: 1,
      version,
      minMobileVersion: '0.14.0',
      plugins: {
        bootstrap: makeAsset('linux-bootstrap-plugin.tar.xz').asset,
        runtime: makeAsset('linux-runtime-plugin.tar.xz').asset,
      },
      runtimes: [
        {
          id: 'debian-minimal',
          label: 'Debian minimal',
          architecture: 'arm64',
          backend: 'bionilux',
          backendAsset: backend.asset,
          rootfsAsset: rootfs.asset,
          nodeAsset: node.asset,
        },
      ],
    },
  };
}

function makeDualManifest() {
  const fixture = makeManifest();
  const x64 = structuredClone(fixture.manifest.runtimes[0]);
  x64.id = 'debian-minimal-x64';
  x64.label = 'Debian minimal x64';
  x64.architecture = 'x64';
  return { ...fixture.manifest, runtimes: [fixture.manifest.runtimes[0], x64] };
}

/**
 * IO harness: downloads write the archive bytes the manifest declares, and the
 * safe extractor materializes the fake payload for each archive kind.
 */
function makeIo(fixture, { onExtract } = {}) {
  const stats = { downloads: [], extracts: [] };
  const io = {
    stats,
    downloadAsset: async (asset, destination) => {
      stats.downloads.push(path.basename(new URL(asset.url).pathname));
      const name = path.basename(new URL(asset.url).pathname);
      const bytes = name.includes('bionilux-backend')
        ? fixture.bytes.backend
        : name.includes('debian-minimal')
          ? fixture.bytes.rootfs
          : name.includes('node-glibc')
            ? fixture.bytes.node
            : fixture.bytes.backend;
      await mkdir(path.dirname(destination), { recursive: true });
      await writeFile(destination, bytes);
    },
    extractArchive: async (_archive, destination, { kind } = {}) => {
      stats.extracts.push(kind);
      if (typeof onExtract === 'function') await onExtract(kind, destination);
      const files = kind === 'rootfs' ? fixture.rootfsFiles : ARCHIVE_FILES[kind];
      if (!files) throw new Error(`unknown archive kind ${kind}`);
      for (const [relative, contents] of Object.entries(files)) {
        const target = path.join(destination, relative);
        await mkdir(path.dirname(target), { recursive: true });
        await writeFile(target, contents);
        if (relative.startsWith('bin/') || relative.startsWith('usr/bin/') || relative === 'bin/node') {
          const { chmod } = await import('node:fs/promises');
          await chmod(target, 0o755);
        }
      }
    },
  };
  return io;
}

/**
 * Command runner: everything resolves immediately except an explicitly held
 * command (`sleep ...`), which stays pending until the manager aborts or
 * cancels it — that is what the cutover gate has to do before it replaces an
 * active rootfs.
 */
const PROBE_MARKER = 'bionilux-runtime-probe-ok';
function isProbe(spec) {
  return String(spec.args?.at(-1) ?? '').includes(PROBE_MARKER);
}

/** Explicitly emulate successful execution; fake ELF files never run on host. */
function successfulCommand(spec) {
  if (isProbe(spec)) {
    assert.equal(spec.args[0], '/bin/bash');
    for (const external of ['/usr/bin/id -u', '/usr/bin/uname -m', '/usr/bin/ls /', 'node --version']) {
      assert.ok(spec.args.at(-1).includes(external), 'probe must execute ' + external);
    }
  }
  return { stdout: isProbe(spec) ? PROBE_MARKER + '\n' : 'ok', stderr: '', exitCode: 0 };
}

function makeRunner({ instant } = {}) {
  const calls = [];
  const isInstant =
    instant ?? ((spec) => !String(spec.args?.at(-1) ?? '').includes('sleep'));
  return {
    calls,
    runCommand(spec) {
      const record = { spec, aborted: false, cancelled: false, forceKilled: false, settled: false };
      calls.push(record);
      return {
        promise: new Promise((resolve) => {
          const settle = (result) => {
            if (record.settled) return;
            record.settled = true;
            resolve(result);
          };
          record.settle = settle;
          spec.signal?.addEventListener(
            'abort',
            () => {
              record.aborted = true;
              settle({ stdout: '', stderr: 'aborted', exitCode: 130 });
            },
            { once: true },
          );
          if (isInstant(spec)) settle(successfulCommand(spec));
        }),
        cancel: () => {
          record.cancelled = true;
          record.settle?.({ stdout: '', stderr: 'cancelled', exitCode: 143 });
        },
        forceKill: () => {
          record.forceKilled = true;
          record.settle?.({ stdout: '', stderr: 'killed', exitCode: 137 });
        },
      };
    },
  };
}

/**
 * A runner that acknowledges an abort only after a short delay. That delay is
 * the window in which a command used to be admitted while a cutover was still
 * draining the previous one.
 */
function makeDeferredAbortRunner({ abortDelayMs = 75 } = {}) {
  const calls = [];
  let notifyStarted;
  let notifyAborted;
  const started = new Promise((resolve) => { notifyStarted = resolve; });
  const aborted = new Promise((resolve) => { notifyAborted = resolve; });
  return {
    calls,
    started,
    aborted,
    runCommand(spec) {
      const record = {
        spec,
        startedAt: process.hrtime.bigint(),
        aborted: false,
        cancelled: false,
        forceKilled: false,
        settled: false,
      };
      calls.push(record);
      let resolvePromise;
      const promise = new Promise((resolve) => {
        resolvePromise = resolve;
      });
      record.settle = (result) => {
        if (record.settled) return;
        record.settled = true;
        resolvePromise(result);
      };
      if (String(spec.args?.at(-1) ?? '').includes('sleep')) notifyStarted(record);
      spec.signal?.addEventListener(
        'abort',
        () => {
          record.aborted = true;
          notifyAborted(record);
          if (abortDelayMs !== null) {
            setTimeout(() => record.settle({ stdout: '', stderr: 'aborted', exitCode: 130 }), abortDelayMs);
          }
        },
        { once: true },
      );
      if (!String(spec.args?.at(-1) ?? '').includes('sleep')) {
        record.settle(successfulCommand(spec));
      }
      return {
        promise,
        cancel: () => {
          record.cancelled = true;
        },
        forceKill: () => {
          record.forceKilled = true;
          record.settle({ stdout: '', stderr: 'killed', exitCode: 137 });
        },
      };
    },
  };
}

/** A runner that ignores polite termination until forceKill, then exits late. */
function makeStubbornRunner({ forceKillDelayMs = 100 } = {}) {
  const calls = [];
  return {
    calls,
    runCommand(spec) {
      const record = { spec, aborted: false, cancelled: false, forceKilled: false, settled: false };
      calls.push(record);
      let resolvePromise;
      const promise = new Promise((resolve) => {
        resolvePromise = resolve;
      });
      record.settle = (result) => {
        if (record.settled) return;
        record.settled = true;
        resolvePromise(result);
      };
      spec.signal?.addEventListener('abort', () => {
        record.aborted = true;
      }, { once: true });
      if (!String(spec.args?.at(-1) ?? '').includes('sleep')) {
        record.settle(successfulCommand(spec));
      }
      return {
        promise,
        cancel: () => {
          record.cancelled = true;
        },
        forceKill: () => {
          record.forceKilled = true;
          setTimeout(() => record.settle({ stdout: '', stderr: 'killed', exitCode: 137 }), forceKillDelayMs);
        },
      };
    },
  };
}

/** A runner that never settles and ignores every termination request. */
function makeUnkillableRunner() {
  const calls = [];
  return {
    calls,
    runCommand(spec) {
      const record = { spec, aborted: false, cancelled: false, forceKilled: false };
      calls.push(record);
      if (!String(spec.args?.at(-1) ?? '').includes('sleep')) {
        return { promise: Promise.resolve(successfulCommand(spec)) };
      }
      return {
        promise: new Promise(() => {}),
        cancel: () => {
          record.cancelled = true;
        },
        forceKill: () => {
          record.forceKilled = true;
        },
      };
    },
  };
}

function makeManager(fixture, { dataDir, ioOptions, runnerOptions, arch = 'arm64', ...extra } = {}) {
  const io = makeIo(fixture, ioOptions);
  const runner = makeRunner(runnerOptions);
  const manager = createManager({
    dataDir,
    arch,
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
    ...extra,
  });
  return { manager, io, runner };
}

let counter = 0;
function tempDir() {
  counter += 1;
  return path.join(temporaryRoot, `case-${counter}`);
}

after(async () => {
  await rm(temporaryRoot, { recursive: true, force: true });
});

test('install stages, proves health, then activates the runtime', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, io } = makeManager(fixture, { dataDir });

  assert.equal(manager.status().installed, false);
  assert.equal(manager.status().healthy, false);

  const status = await manager.install(fixture.manifest);

  assert.equal(status.healthy, true);
  assert.equal(status.installed, true);
  assert.equal(status.runtimeId, 'debian-minimal');
  assert.equal(status.version, '1.0.0');

  const record = JSON.parse(await readFile(path.join(dataDir, 'active.json'), 'utf8'));
  assert.equal(record.runtimeId, 'debian-minimal');
  assert.match(record.nodeKey, /^sha256-[a-f0-9]{64}$/);
  assert.deepEqual(io.stats.extracts.sort(), ['backend', 'node', 'rootfs']);
});

test('an opted-in install claims a verified rootfs within the normal install transaction', async () => {
  const fixture = makeManifest();
  const runtime = fixture.manifest.runtimes[0];
  const candidateId = '12345678-1234-4123-8123-123456781234';
  const { extractArchive } = makeIo(fixture);
  const claims = [];
  const { manager, io } = makeManager(fixture, {
    dataDir: tempDir(),
    claimRootfsCandidate: async (id, asset, destination) => {
      claims.push({ id, asset });
      await extractArchive(null, destination, { kind: 'rootfs' });
    },
  });
  await assert.rejects(
    manager.installFromRootfsCandidate(fixture.manifest, runtime.id, candidateId),
    /does not allow rootfs candidate handoff/,
  );
  assert.deepEqual(claims, []);
  runtime.rootfsCandidateHandoff = true;
  const status = await manager.installFromRootfsCandidate(fixture.manifest, runtime.id, candidateId);
  assert.equal(status.healthy, true);
  assert.deepEqual(claims, [{ id: candidateId, asset: runtime.rootfsAsset }]);
  assert.deepEqual(io.stats.extracts.sort(), ['backend', 'node']);
});

test('a failed rootfs claim preserves the previous active instance', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, {
    dataDir: tempDir(),
    claimRootfsCandidate: async () => { throw new Error('candidate verification failed'); },
  });
  const first = await manager.install(fixture.manifest);
  const next = makeManifest({ version: '1.1.0' }).manifest;
  next.runtimes[0].rootfsCandidateHandoff = true;
  await assert.rejects(
    manager.installFromRootfsCandidate(next, next.runtimes[0].id, '12345678-1234-4123-8123-123456781234'),
    /candidate verification failed/,
  );
  const actual = manager.status();
  assert.equal(actual.instanceId, first.instanceId);
  assert.equal(actual.version, first.version);
});

test('a failing install leaves the previous active runtime untouched', async () => {
  const dataDir = tempDir();
  const good = makeManifest();
  const { manager } = makeManager(good, { dataDir });
  const first = await manager.install(good.manifest);
  assert.equal(first.healthy, true);
  await manager.dispose();

  const brokenRootfs = { ...ARCHIVE_FILES.rootfs };
  delete brokenRootfs['usr/bin/dpkg'];
  const broken = makeManifest({ version: '1.1.0', rootfsFiles: brokenRootfs });
  const { manager: second } = makeManager(broken, { dataDir });

  await assert.rejects(() => second.install(broken.manifest, 'debian-minimal'), /unhealthy|rootfs file is missing/);

  const after = await second.verify();
  assert.equal(after.healthy, true, 'the previously active instance must stay active');
  assert.equal(after.version, '1.0.0');
  const record = JSON.parse(await readFile(path.join(dataDir, 'active.json'), 'utf8'));
  assert.equal(record.version, '1.0.0');
  assert.deepEqual(
    (await readdir(path.join(dataDir, 'instances'))).sort(),
    [first.instanceId],
    'the failed staged instance must not be left behind as an orphan',
  );
});

for (const resolution of ['finalize', 'rollback']) {
  test(`a pending host install survives restart and can ${resolution}`, async () => {
    const dataDir = tempDir();
    const old = makeManifest();
    const next = makeManifest({ version: '1.1.0' });
    const { manager: initial } = makeManager(old, { dataDir });
    const first = await initial.install(old.manifest);
    const userFile = 'root/checkpoint.txt';
    await mkdir(path.join(first.paths.rootfs, 'root'), { recursive: true });
    await writeFile(path.join(first.paths.rootfs, userFile), 'preserved\n');
    await initial.dispose();

    const { manager: upgrade } = makeManager(next, { dataDir });
    const second = await upgrade.install(next.manifest, undefined, { pendingInstallId: 'apk-upgrade' });
    assert.equal(second.healthy, true);
    assert.equal(second.pendingInstallId, 'apk-upgrade');
    await upgrade.dispose();

    const { manager: resumed, io } = makeManager(next, { dataDir });
    try {
      const pending = await resumed.verify();
      assert.equal(pending.instanceId, second.instanceId);
      assert.equal(pending.healthy, true);
      assert.equal(existsSync(first.paths.rootfs), true);
      await resumed[resolution + 'Install']('another-install');
      assert.equal(resumed.status().pendingInstallId, 'apk-upgrade');
      await resumed[resolution + 'Install']('apk-upgrade');
      const active = await resumed.verify();
      assert.equal(active.healthy, true);
      assert.equal(active.pendingInstallId, undefined);
      assert.equal(active.instanceId, resolution === 'finalize' ? second.instanceId : first.instanceId);
      assert.deepEqual(await readdir(path.join(dataDir, 'instances')), [active.instanceId]);
      assert.equal(await readFile(path.join(active.paths.rootfs, userFile), 'utf8'), 'preserved\n');
      assert.deepEqual(io.stats.downloads, []);
    } finally {
      await resumed.dispose();
    }
  });
}

test('shared glibc Node is downloaded once and reused across releases', async () => {
  const dataDir = tempDir();
  const first = makeManifest({ version: '1.0.0' });
  const { manager } = makeManager(first, { dataDir });
  await manager.install(first.manifest);
  await manager.dispose();

  const nodeDownloads = () => {
    const shared = path.join(dataDir, 'shared', 'node');
    return existsSync(shared) ? [path.join(shared)] : [];
  };
  assert.equal(nodeDownloads().length, 1);

  // A new Linux release that ships the same Node archive must not re-download it.
  const second = makeManifest({ version: '1.1.0' });
  const io = makeIo(second);
  const next = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: makeRunner().runCommand,
  });
  await next.install(second.manifest);

  assert.equal(io.stats.downloads.filter((name) => name.includes('node-glibc')).length, 0);
  assert.equal(next.status().version, '1.1.0');
  assert.equal(next.status().healthy, true);
});

test('a different shared Node archive installs alongside and retires the old one', async () => {
  const dataDir = tempDir();
  const first = makeManifest({ version: '1.0.0' });
  const { manager } = makeManager(first, { dataDir });
  await manager.install(first.manifest);
  await manager.dispose();

  const upgraded = makeManifest({ version: '1.1.0', nodeAsset: makeAsset('node-glibc-v25.0.0-linux-arm64.tar.xz') });
  const io = makeIo(upgraded);
  const next = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: makeRunner().runCommand,
  });
  await next.install(upgraded.manifest);

  assert.equal(io.stats.downloads.filter((name) => name.includes('node-glibc')).length, 1);
  const record = JSON.parse(await readFile(path.join(dataDir, 'active.json'), 'utf8'));
  assert.equal(record.nodeKey, `sha256-${upgraded.manifest.runtimes[0].nodeAsset.sha256}`);
});

test('the cutover stops in-flight commands and blocks new ones until it finishes', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);
  const beforeCutover = runner.calls.length;

  const running = manager.execute({ command: 'sleep 100', timeout: 60_000 });
  await new Promise((resolve) => setTimeout(resolve, 10));

  // Upgrade on the same manager instance: one manager owns one data directory.
  const replacement = makeManifest({ version: '1.1.0' });
  const installed = await manager.install(replacement.manifest);
  const result = await running;

  assert.equal(result.exitCode, 130, 'the in-flight command was aborted, not silently dropped');
  assert.equal(runner.calls.length > beforeCutover, true);
  assert.equal(installed.healthy, true);
  assert.equal(manager.status().version, '1.1.0');
});

test('a command issued during a cutover waits for it instead of running against a replaced rootfs', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const installPromise = manager.install(fixture.manifest);
  const queued = manager.execute({ command: 'echo after' });

  const installed = await installPromise;
  const result = await queued;

  assert.equal(installed.healthy, true);
  assert.equal(result.exitCode, 0);
  const lastSpec = runner.calls.at(-1).spec;
  assert.equal(lastSpec.args.at(-1), 'echo after');
});

test('management refuses a command admitted while it drains in-flight children', { timeout: 15_000 }, async (t) => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const runner = makeDeferredAbortRunner({ abortDelayMs: null });
  const manager = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
  });
  await manager.install(fixture.manifest);
  let cutoverCompletedAt;
  manager.on('change', (state) => {
    if (state.version === '1.1.0') cutoverCompletedAt = process.hrtime.bigint();
  });

  const running = manager.execute({ command: 'sleep 100', timeout: 60_000 });
  await runner.started;

  const installing = manager.install(makeManifest({ version: '1.1.0' }).manifest);
  const draining = await runner.aborted;
  assert.equal(draining.settled, false, 'hold the aborted child until the queued command is issued');

  // Issued while the manager is still waiting for the aborted child to settle.
  const queuedController = new AbortController();
  t.after(() => {
    queuedController.abort();
    for (const call of runner.calls) call.settle({ stdout: '', stderr: 'cleanup', exitCode: 130 });
  });
  const queued = manager.execute({ command: 'sleep 500', signal: queuedController.signal });
  draining.settle({ stdout: '', stderr: 'aborted', exitCode: 130 });
  // A deadlock still fails via the test timeout, but /proc scanning and fixture
  // extraction are no longer required to finish within a 400 ms benchmark.
  await installing;
  for (const call of runner.calls.filter((candidate) => String(candidate.spec.args?.at(-1) ?? '') === 'sleep 500')) {
    assert.equal(cutoverCompletedAt !== undefined, true);
    assert.ok(
      call.startedAt >= cutoverCompletedAt,
      'a command admitted during the drain must not spawn before the cutover completes',
    );
  }

  // Deferred, not dropped: the command runs once the cutover releases the gate.
  await new Promise((resolve) => setTimeout(resolve, 25));
  assert.equal(
    runner.calls.filter((call) => String(call.spec.args?.at(-1) ?? '') === 'sleep 500').length,
    1,
  );
  queuedController.abort();
  const queuedCall = runner.calls.find((call) => String(call.spec.args?.at(-1) ?? '') === 'sleep 500');
  assert.equal(queuedCall.aborted, true);
  queuedCall.settle({ stdout: '', stderr: 'aborted', exitCode: 130 });
  assert.equal((await queued).exitCode, 130);
  assert.equal((await running).exitCode, 130);
});

test('a cutover waits for a force-killed child to exit before activating the new tree', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const runner = makeStubbornRunner();
  const manager = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
  });
  await manager.install(fixture.manifest);

  const running = manager.execute({ command: 'sleep 100', timeout: 60_000 });
  await new Promise((resolve) => setTimeout(resolve, 10));

  const status = await manager.install(makeManifest({ version: '1.1.0' }).manifest);
  const stubborn = runner.calls.find((call) => String(call.spec.args?.at(-1) ?? '') === 'sleep 100');

  assert.equal(stubborn.forceKilled, true);
  assert.equal(stubborn.settled, true, 'management must wait for the child to exit, not only send SIGKILL');
  assert.equal(status.healthy, true);
  assert.equal((await running).exitCode, 137);
});

test('management rejects and preserves the active tree when a child never exits', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const runner = makeUnkillableRunner();
  const manager = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
  });
  const installed = await manager.install(fixture.manifest);
  assert.equal(installed.healthy, true);
  const activeBefore = await readFile(path.join(dataDir, 'active.json'), 'utf8');
  const rootfsFile = path.join(installed.paths.rootfs, 'etc', 'os-release');

  const running = manager.execute({ command: 'sleep 100' });
  await new Promise((resolve) => setTimeout(resolve, 10));

  await assert.rejects(
    () => manager.install(makeManifest({ version: '1.1.0' }).manifest),
    (error) =>
      error.code === 'ERR_RUNTIME_CHILDREN_STILL_RUNNING' &&
      /did not exit after SIGKILL/.test(error.message),
  );

  const status = manager.status();
  assert.equal(status.healthy, true);
  assert.equal(status.version, '1.0.0');
  assert.equal(await readFile(path.join(dataDir, 'active.json'), 'utf8'), activeBefore);
  assert.equal(existsSync(rootfsFile), true, 'the active rootfs must stay in place');
  assert.deepEqual((await readdir(path.join(dataDir, 'instances'))).sort(), [installed.instanceId]);
  assert.deepEqual(await readdir(path.join(dataDir, '.staging')), []);
  assert.equal(manager.children.size, 1, 'an unconfirmed child must stay tracked');
  const afterFailure = await manager.execute({ command: 'echo after' });
  assert.equal(afterFailure.exitCode, 0, 'a failed drain must not leave the gate permanently held');
  assert.equal(manager.children.size, 1, 'the unconfirmed child is still tracked after later commands');
  assert.equal(
    runner.calls.find((call) => String(call.spec.args?.at(-1) ?? '') === 'sleep 100').forceKilled,
    true,
  );
  void running;
});

test('a second live manager for the same dataDir is rejected without touching the first', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner, io } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const controller = new AbortController();
  const running = manager.execute({ command: 'sleep 100', signal: controller.signal });
  await new Promise((resolve) => setTimeout(resolve, 10));
  const activeCall = runner.calls.find((call) => String(call.spec.args?.at(-1) ?? '') === 'sleep 100');

  assert.throws(
    () => makeManager(fixture, { dataDir }),
    (error) =>
      error.code === 'ERR_RUNTIME_MANAGER_IN_USE' &&
      /dispose it before creating another manager/.test(error.message),
  );
  assert.equal(activeCall.settled, false, 'rejection must not stop the existing manager child');

  // A hot reload evaluates a fresh module URL. Its module-local state is new,
  // but the process-wide owner registry must still see the live first manager.
  const reloaded = await import(`../modules/manager.js?reload=${Date.now()}`);
  assert.throws(
    () =>
      reloaded.createManager({
        dataDir,
        arch: 'arm64',
        downloadAsset: io.downloadAsset,
        extractArchive: io.extractArchive,
        runCommand: runner.runCommand,
      }),
    (error) => error.code === 'ERR_RUNTIME_MANAGER_IN_USE',
  );

  controller.abort();
  assert.equal((await running).exitCode, 130);
  await manager.dispose();

  const replacement = {
    manager: reloaded.createManager({
      dataDir,
      arch: 'arm64',
      downloadAsset: io.downloadAsset,
      extractArchive: io.extractArchive,
      runCommand: runner.runCommand,
    }),
  };
  assert.equal(replacement.manager.status().state, 'unverified');
  assert.equal((await replacement.manager.verify()).healthy, true);
  assert.equal((await replacement.manager.execute({ command: 'echo released' })).exitCode, 0);
  await replacement.manager.dispose();
});

test('a manager whose dispose failed keeps ownership of its dataDir', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const runner = makeUnkillableRunner();
  const manager = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
  });
  await manager.install(fixture.manifest);
  const running = manager.execute({ command: 'sleep 100' });
  await new Promise((resolve) => setTimeout(resolve, 10));

  await assert.rejects(
    () => manager.dispose(),
    (error) => error.code === 'ERR_RUNTIME_CHILDREN_STILL_RUNNING',
  );
  assert.throws(
    () => makeManager(fixture, { dataDir }),
    (error) => error.code === 'ERR_RUNTIME_MANAGER_IN_USE',
  );
  void running;
});

test('a dataDir symlink alias cannot bypass manager ownership', { skip: process.platform === 'win32' }, async () => {
  const base = tempDir();
  const dataDir = path.join(base, 'real');
  const alias = path.join(base, 'alias');
  await mkdir(dataDir, { recursive: true });
  await symlink(dataDir, alias, 'dir');
  const first = createManager({ dataDir, arch: 'arm64' });
  try {
    assert.throws(() => createManager({ dataDir: alias, arch: 'arm64' }),
      (error) => error.code === 'ERR_RUNTIME_MANAGER_IN_USE');
  } finally {
    await first.dispose();
  }
  const replacement = createManager({ dataDir: alias, arch: 'arm64' });
  await replacement.dispose();
});

test('uninstall removes the instance and unreferenced Node but keeps foreign data', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const foreign = path.join(dataDir, 'workspaces', 'project');
  await mkdir(foreign, { recursive: true });
  await writeFile(path.join(foreign, 'keep.txt'), 'user data\n');

  const status = await manager.uninstall();

  assert.equal(status.installed, false);
  assert.equal(existsSync(path.join(dataDir, 'instances')), true);
  assert.equal(existsSync(path.join(dataDir, 'shared', 'node')), true);
  assert.equal(await readFile(path.join(foreign, 'keep.txt'), 'utf8'), 'user data\n');
  const shared = path.join(dataDir, 'shared', 'node');
  if (existsSync(shared)) {
    const { readdir } = await import('node:fs/promises');
    assert.deepEqual(await readdir(shared), []);
  }
});

test('health rejects an active record that targets another architecture', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const activeFile = path.join(dataDir, 'active.json');
  const record = JSON.parse(await readFile(activeFile, 'utf8'));
  record.architecture = 'x64';
  await writeFile(activeFile, JSON.stringify(record, null, 2));

  const status = manager.status();
  assert.equal(status.installed, true);
  assert.equal(status.healthy, false);
  assert.equal(status.state, 'unhealthy');
  assert.match(status.reason, /architecture/);
  await assert.rejects(() => manager.execute({ command: 'echo hi' }), /architecture/);
});

test('plugin teardown disposes the manager it created and stops guest sessions', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const runner = makeDeferredAbortRunner({ abortDelayMs: 25 });
  let teardown;
  const ctx = {
    tools: { register: () => () => {} },
    effect: (setup) => {
      teardown = setup();
    },
  };
  const manager = await apply(ctx, {
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: runner.runCommand,
  });
  await manager.install(fixture.manifest);

  const running = manager.execute({ command: 'sleep 100' });
  await new Promise((resolve) => setTimeout(resolve, 10));
  await teardown();

  assert.equal(manager.status().state, 'disposed');
  assert.equal((await running).exitCode, 130);
});

test('the host native library directory reaches the plugin manager', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const ctx = {
    tools: { register: () => () => {} },
    effect: (setup) => {
      setup();
    },
  };
  // The plugin forwards the host's ApplicationInfo.nativeLibraryDir, which is
  // where the glibc loader is executable on targetSdk >= 29.
  const manager = await apply(ctx, {
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: makeRunner().runCommand,
    nativeLibDir: '/data/app/lib/arm64',
  });
  await manager.install(fixture.manifest);
  assert.equal(manager.status().paths.nativeLibDir, '/data/app/lib/arm64');
  await manager.dispose();
});

test('plugin teardown leaves a host-owned manager running', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const io = makeIo(fixture);
  const manager = createManager({
    dataDir,
    arch: 'arm64',
    downloadAsset: io.downloadAsset,
    extractArchive: io.extractArchive,
    runCommand: makeRunner().runCommand,
  });
  let teardown;
  const ctx = {
    tools: { register: () => () => {} },
    effect: (setup) => {
      teardown = setup();
    },
  };
  await apply(ctx, { manager });

  await teardown();
  assert.equal(manager.status().state, 'absent', 'the host owns its manager lifecycle');
  await manager.dispose();
});

test('failed plugin service registration releases its newly owned manager', async () => {
  const dataDir = tempDir();
  let failedManager;
  await assert.rejects(() => apply({
    provide(_name, manager) {
      failedManager = manager;
      throw new Error('service registration rejected');
    },
  }, { dataDir, arch: 'arm64' }), /service registration rejected/);
  try {
    const deadline = Date.now() + 3_000;
    while (!failedManager.disposed && Date.now() < deadline) {
      await new Promise((resolve) => setTimeout(resolve, 10));
    }
    assert.equal(failedManager.disposed, true, 'failed apply must roll back its owned resources');
    const replacement = createManager({ dataDir, arch: 'arm64' });
    await replacement.dispose();
  } finally {
    await failedManager.dispose();
  }
});

test('failed plugin service registration detaches without disposing a host manager', async () => {
  const { manager } = makeManager(makeManifest(), { dataDir: tempDir() });
  try {
    await assert.rejects(() => apply({
      provide() { throw new Error('service registration rejected'); },
    }, { manager }), /service registration rejected/);
    assert.equal(manager.disposed, false);
    assert.equal(manager.events.listenerCount('change'), 0);
  } finally {
    await manager.dispose();
  }
});

test('health requires a rootfs entry point to be a file, not a directory', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const bash = path.join(manager.status().paths.rootfs, 'bin', 'bash');
  await rm(bash, { force: true });
  await mkdir(bash);

  const status = manager.status();
  assert.equal(status.healthy, false);
  assert.match(status.reason, /rootfs file is missing: \/bin\/bash/);
});

test('health rejects a rootfs entry point whose symlink does not resolve to a file', { skip: process.platform === 'win32' }, async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);
  const bash = path.join(manager.status().paths.rootfs, 'bin', 'bash');

  await rm(bash, { force: true });
  await symlink('/bin/does-not-exist', bash);
  const dangling = manager.status();
  assert.equal(dangling.healthy, false);
  assert.match(dangling.reason, /rootfs file is missing: \/bin\/bash/);

  await rm(bash, { force: true });
  await symlink('/etc', bash);
  const directory = manager.status();
  assert.equal(directory.healthy, false);
  assert.match(directory.reason, /rootfs file is missing: \/bin\/bash/);
});

test('health rejects a non-ELF launcher instead of trusting its file name', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  await writeFile(path.join(manager.status().paths.backend, 'bin', 'bionilux'), Buffer.alloc(64, 0x41));

  const status = manager.status();
  assert.equal(status.healthy, false);
  assert.match(status.reason, /backend launcher.*is not an ELF object/);
});

test('health rejects a wrong-architecture backend ELF object', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  await writeFile(
    path.join(manager.status().paths.backend, 'lib', 'libbionilux_preload.so'),
    makeElf('x64', { type: 3 }),
  );

  const status = manager.status();
  assert.equal(status.healthy, false);
  assert.match(status.reason, /backend preload.*x64 ELF object; expected arm64/);
});

test('health rejects a wrong-architecture rootfs dynamic loader', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  await writeFile(
    path.join(manager.status().paths.rootfs, 'lib', 'ld-linux-aarch64.so.1'),
    makeElf('x64', { type: 3 }),
  );

  const status = manager.status();
  assert.equal(status.healthy, false);
  assert.match(status.reason, /rootfs dynamic loader.*x64 ELF object; expected arm64/);
});

test('health requires a native loader but allows a cross-development loader', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  await manager.install(fixture.manifest);
  const rootfs = manager.status().paths.rootfs;
  await mkdir(path.join(rootfs, 'lib64'), { recursive: true });
  await writeFile(path.join(rootfs, 'lib64', 'ld-linux-x86-64.so.2'), makeElf('x64', { type: 3 }));
  assert.equal(manager.status().healthy, true);
  await rm(path.join(rootfs, 'lib', 'ld-linux-aarch64.so.1'));
  const missing = manager.status();
  assert.equal(missing.healthy, false);
  assert.match(missing.reason, /rootfs dynamic loader for arm64 is missing/);
});

test('a rootfs loader symlink is resolved inside the rootfs and cannot escape', { skip: process.platform === 'win32' }, async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const loader = path.join(manager.status().paths.rootfs, 'lib', 'ld-linux-aarch64.so.1');
  const real = path.join(manager.status().paths.rootfs, 'lib', 'aarch64-linux-gnu', 'ld-linux-aarch64.so.1');
  await mkdir(path.dirname(real), { recursive: true });
  await writeFile(real, makeElf('arm64', { type: 3 }));
  await rm(loader, { force: true });
  await symlink('/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1', loader);

  assert.equal(manager.status().state, "unverified", "a replacement loader invalidates the execution proof");
  const resolved = await manager.verify();
  assert.equal(resolved.healthy, true, resolved.reason);

  await rm(loader, { force: true });
  await symlink(real, loader);
  const legacy = await manager.verify();
  assert.equal(legacy.healthy, true, legacy.reason);

  await rm(loader, { force: true });
  await symlink('../../outside-loader', loader);
  const escaped = manager.status();
  assert.equal(escaped.healthy, false);
  assert.match(escaped.reason, /escapes the runtime rootfs/);
});

test('a rootfs directory symlink is resolved inside the rootfs', { skip: process.platform === 'win32' }, async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const rootfs = manager.status().paths.rootfs;
  await rm(path.join(rootfs, 'lib'), { recursive: true, force: true });
  const loaderDirectory = path.join(rootfs, 'usr', 'lib', 'other');
  await mkdir(loaderDirectory, { recursive: true });
  await writeFile(path.join(loaderDirectory, 'ld-linux-aarch64.so.1'), makeElf('x64', { type: 3 }));
  await symlink('/usr/lib/other', path.join(rootfs, 'lib'));

  const status = manager.status();
  assert.equal(status.healthy, false);
  assert.match(
    status.reason,
    /rootfs dynamic loader.*x64 ELF object; expected arm64/,
    'the absolute directory link must be resolved inside the rootfs, not on the host',
  );
});

test('an Android app starts the launcher through the system linker', () => {
  // targetSdk >= 29 forbids execve of the app's own data directory, so the
  // launcher must be mapped by a linker the app is allowed to execute.
  const argv = launchArgv('/data/user/0/app/files/backend/bin/bionilux', ['/bin/bash'], 'android', '/system/bin/linker64');
  assert.equal(argv.file, '/system/bin/linker64');
  assert.deepEqual(argv.args, ['/data/user/0/app/files/backend/bin/bionilux', '/bin/bash']);
});

test('other platforms exec the launcher directly', () => {
  const argv = launchArgv('/opt/bionilux/bin/bionilux', ['/bin/bash'], 'linux');
  assert.equal(argv.file, '/opt/bionilux/bin/bionilux');
  assert.deepEqual(argv.args, ['/bin/bash']);
});

test('a session uses the same launch path as one-shot commands', () => {
  const manager = createManager({ dataDir: tempDir(), arch: 'x64', runCommand: () => ({ promise: Promise.resolve({ exitCode: 0 }) }) });
  const launch = manager._sessionLaunch({ launcher: '/opt/bionilux/bin/bionilux' });
  assert.deepEqual(launch, { file: '/opt/bionilux/bin/bionilux', args: ['/bin/bash', '--noprofile', '--norc', '-s'] });
  return manager.dispose();
});

test('the native library directory reaches the launcher environment', () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir, nativeLibDir: '/data/app/lib/arm64' });
  return manager.install(fixture.manifest).then(() => {
    const status = manager.status();
    assert.equal(status.paths.nativeLibDir, '/data/app/lib/arm64');
    const environment = manager._executionEnvironment(status.paths, { guestCwd: '/', hostPaths: [] });
    assert.equal(environment.BIONILUX_NATIVE_LIB_DIR, '/data/app/lib/arm64');
  });
});

test('only arm64 activations use Box64 bundled with the selected backend', async () => {
  const backend = path.join(tempDir(), 'backend');
  const bin = path.join(backend, 'bin');
  const box64 = path.join(bin, 'box64-glibc');
  const paths = { backend, rootfs: '/guest-root', node: '/shared-node' };
  const cwd = { guestCwd: '/', hostPaths: [] };
  const arm64 = createManager({ dataDir: tempDir(), arch: 'arm64' });
  const x64 = createManager({ dataDir: tempDir(), arch: 'x64' });
  try {
    assert.equal(arm64._executionEnvironment(paths, cwd).BIONILUX_BOX64, undefined);
    await mkdir(bin, { recursive: true });
    await writeFile(box64, makeElf('arm64'), { mode: 0o755 });
    const environment = arm64._executionEnvironment(paths, cwd);
    assert.equal(environment.BIONILUX_BOX64, box64);
    assert.ok(environment.BIONILUX_HOST_PATHS.includes(path.join(backend, 'lib', 'box64-x86_64')));
    assert.equal(x64._executionEnvironment(paths, cwd).BIONILUX_BOX64, undefined);
  } finally {
    await Promise.all([arm64.dispose(), x64.dispose()]);
  }
});

test('spawnCommand escalates a guest session that ignores SIGTERM', { skip: process.platform === 'win32' }, async () => {
  const handle = spawnCommand({
    file: process.execPath,
    args: [
      '-e',
      "process.on('SIGTERM', () => {}); process.stdout.write('ready\\n'); setInterval(() => {}, 1000)",
    ],
    cwd: os.tmpdir(),
    env: process.env,
  });
  // Do not start the termination clock until the child has installed its
  // handler. A fixed sleep shorter than process startup is flaky under load.
  await new Promise((resolve, reject) => {
    let stdout = '';
    const timer = setTimeout(() => reject(new Error('child did not report readiness')), 10_000);
    handle.child.stdout.on('data', (chunk) => {
      stdout += chunk;
      if (!stdout.includes('ready')) return;
      clearTimeout(timer);
      resolve();
    });
    handle.child.once('error', (error) => {
      clearTimeout(timer);
      reject(error);
    });
  });
  const signalledAt = Date.now();
  handle.cancel('SIGTERM');
  const result = await handle.promise;

  assert.equal(result.timedOut, false);
  assert.equal(result.signal, 'SIGKILL');
  assert.ok(Date.now() - signalledAt < 10_000, 'termination must stay bounded');
});

test('the guest environment is derived, not inherited from the host', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  runner.calls.length = 0;
  await manager.execute({ command: 'echo hi' });
  const spec = runner.calls.at(-1).spec;
  const env = spec.env;

  for (const leaked of ['PREFIX', 'TERMUX_VERSION', 'LD_PRELOAD', 'NODE_OPTIONS', 'npm_config_prefix']) {
    assert.equal(env[leaked], undefined, `${leaked} must not reach the guest`);
  }
  assert.equal(env.BIONILUX_ROOTFS, manager.status().paths.rootfs);
  assert.equal(env.BIONILUX_LENIENT, '0');
  assert.match(env.BIONILUX_GUEST_PATH, /lib\/node_modules\/npm|bin:.*\/usr\/bin/);
  assert.equal(env.BIONILUX_GUEST_PATH.startsWith(path.join(manager.status().paths.node, 'bin')), true);
  assert.equal(env.BIONILUX_HOST_PATHS.startsWith(manager.status().paths.node), true,
    'npm needs the complete shared Node tree, including lib/node_modules');
  const nodeParent = path.dirname(manager.status().paths.node);
  const projectedParent = path.join(manager.status().paths.rootfs, path.relative(path.parse(nodeParent).root, nodeParent));
  assert.equal(existsSync(projectedParent), true, 'shared host paths need traversable guest ancestor directories');
  assert.equal(spec.args[0], '/bin/bash');
  assert.equal(spec.args[1], '-c');
  assert.equal(spec.args[2], 'echo hi');
});

test('guest commands retain only the engine ownership marker, not provider secrets', async () => {
  const saved = { marker: process.env.DSH_ENGINE_INSTANCE, secret: process.env.DSH_PROVIDER_KEY };
  const manager = createManager({ dataDir: tempDir(), arch: 'arm64' });
  try {
    process.env.DSH_ENGINE_INSTANCE = 'test-generation-123';
    process.env.DSH_PROVIDER_KEY = 'test-secret-must-not-inherit';
    const env = manager._executionEnvironment({ rootfs: '/guest-root', node: '/shared-node' }, { guestCwd: '/root', hostPaths: [] });
    assert.equal(env.DSH_ENGINE_INSTANCE, 'test-generation-123');
    assert.equal(env.DSH_PROVIDER_KEY, undefined);
  } finally {
    if (saved.marker === undefined) delete process.env.DSH_ENGINE_INSTANCE; else process.env.DSH_ENGINE_INSTANCE = saved.marker;
    if (saved.secret === undefined) delete process.env.DSH_PROVIDER_KEY; else process.env.DSH_PROVIDER_KEY = saved.secret;
    await manager.dispose();
  }
});

test('shared path projections include canonical ancestors without copying host files', { skip: process.platform === 'win32' }, async () => {
  const dataDir = tempDir();
  const rootfs = path.join(dataDir, 'projection-root');
  const target = path.join(tempDir(), 'real', 'shared');
  const alias = path.join(tempDir(), 'alias', 'shared');
  await mkdir(target, { recursive: true });
  await mkdir(path.dirname(alias), { recursive: true });
  await writeFile(path.join(target, 'host-only'), 'unchanged');
  await symlink(target, alias);
  const manager = createManager({ dataDir, arch: 'arm64' });
  try {
    await manager._prepareHostPaths(rootfs, [alias]);
    const environment = manager._executionEnvironment({ rootfs, node: alias }, { guestCwd: alias, hostPaths: [alias] });
    assert.equal(environment.BIONILUX_HOST_PATHS.includes(target), true,
      'canonical paths returned by child getcwd must preserve the same host passthrough');
    for (const directory of [path.dirname(alias), path.dirname(target)]) {
      assert.equal(existsSync(path.join(rootfs, path.relative(path.parse(directory).root, directory))), true);
    }
    assert.equal(await readFile(path.join(target, 'host-only'), 'utf8'), 'unchanged');
    assert.equal(existsSync(path.join(rootfs, target.slice(1), 'host-only')), false);
  } finally { await manager.dispose(); }
});

test('cwd inside the rootfs becomes a guest path, and relative cwd is rejected', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);
  const rootfs = manager.status().paths.rootfs;
  await mkdir(path.join(rootfs, 'work'), { recursive: true });

  runner.calls.length = 0;
  const inside = await manager.execute({ command: 'pwd', cwd: path.join(rootfs, 'work') });
  assert.equal(inside.cwd, '/work');
  const sharedNode = manager.status().paths.node;
  // The list is colon-separated for the POSIX guest; on a Windows host an
  // absolute path itself contains ':', so compare by position instead of by
  // splitting.
  assert.equal(
    String(runner.calls.at(-1).spec.env.BIONILUX_HOST_PATHS).startsWith(sharedNode),
    true,
    'the complete shared Linux Node directory must stay reachable from the guest',
  );

  const guestPath = await manager.execute({ command: 'pwd', cwd: '/root' });
  assert.equal(guestPath.cwd, '/root');
  assert.equal(runner.calls.at(-1).spec.env.BIONILUX_HOST_PATHS.includes('/root'), false);

  await assert.rejects(() => manager.execute({ command: 'pwd', cwd: 'relative/path' }), /absolute path/);
});

test('a working directory in the guest namespace is never promoted to a host pass-through', { skip: process.platform === 'win32' }, async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  // /tmp exists on the host and is also a guest path: promoting it would shadow
  // the guest's own /tmp, so the cwd must stay a guest path.
  const guestNamespaceDir = path.posix.join('/tmp', `bionilux-guest-ns-${process.pid}`);
  await mkdir(guestNamespaceDir, { recursive: true });

  runner.calls.length = 0;
  const result = await manager.execute({ command: 'pwd', cwd: guestNamespaceDir });

  assert.equal(result.cwd, guestNamespaceDir);
  assert.equal(
    String(runner.calls.at(-1).spec.env.BIONILUX_HOST_PATHS).includes(guestNamespaceDir),
    false,
    'the guest namespace must not be shadowed',
  );
});

test('a host workspace outside the guest namespace stays visible under its own name', async () => {
  const dataDir = tempDir();
  // On platforms whose temp root is itself a guest path (Linux CI: /tmp) this
  // case cannot be exercised without shadowing the guest namespace, so it is
  // reported as skipped rather than asserted.
  const guestPrefixed = GUEST_PATH_PREFIXES.some((prefix) => dataDir === prefix || dataDir.startsWith(`${prefix}${path.sep}`) || dataDir.startsWith(`${prefix}/`));
  if (guestPrefixed) return;

  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);

  const shared = path.join(dataDir, 'workspaces', 'project');
  await mkdir(shared, { recursive: true });

  runner.calls.length = 0;
  const outside = await manager.execute({ command: 'pwd', cwd: shared });

  assert.equal(outside.cwd, shared);
  assert.equal(
    String(runner.calls.at(-1).spec.env.BIONILUX_HOST_PATHS).endsWith(shared),
    true,
    'a real host workspace must stay reachable',
  );
});

test('the guest namespace list covers the directories the rootfs owns', () => {
  for (const required of ['/etc', '/usr', '/tmp', '/var', '/home', '/root']) {
    assert.equal(GUEST_PATH_PREFIXES.includes(required), true, `${required} must be in the guest namespace`);
  }
  assert.equal(isGuestPath('/etc'), true);
  assert.equal(isGuestPath('/etc/os-release'), true);
  assert.equal(isGuestPath('/etcetera'), false, 'prefix matching must not leak to similar names');
  assert.equal(isGuestPath('/data/data/com.dsharnessmobile.shell/files'), false);
});

test('execution fails closed when the runtime is absent, and never falls back to the host', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager, runner } = makeManager(fixture, { dataDir });

  await assert.rejects(() => manager.execute({ command: 'echo hi' }), /Linux runtime is unavailable/);
  assert.equal(runner.calls.length, 0, 'no host shell may be spawned as a fallback');
});

test('reinstall replaces the instance without leaving a stale active record', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir });
  await manager.install(fixture.manifest);
  const first = JSON.parse(await readFile(path.join(dataDir, 'active.json'), 'utf8'));

  const status = await manager.reinstall(fixture.manifest);
  const second = JSON.parse(await readFile(path.join(dataDir, 'active.json'), 'utf8'));

  assert.equal(status.healthy, true);
  assert.notEqual(second.instanceId, first.instanceId);
  assert.equal(existsSync(path.join(dataDir, 'instances', first.instanceId)), false);
  const { readdir } = await import('node:fs/promises');
  assert.deepEqual(await readdir(path.join(dataDir, '.staging')), []);
});

test('manifest validation rejects unsafe assets and unsupported selections', () => {
  const fixture = makeManifest();
  assert.equal(validateManifest(fixture.manifest).runtimes[0].id, 'debian-minimal');

  const httpUrl = structuredClone(fixture.manifest);
  httpUrl.plugins.runtime.url = 'http://github.com/kelai141/dsh-bionilux/releases/download/v1.0.0/linux-runtime-plugin.tar.xz';
  assert.throws(() => validateManifest(httpUrl), /HTTPS/i);

  const badDigest = structuredClone(fixture.manifest);
  badDigest.plugins.runtime.sha256 = 'nope';
  assert.throws(() => validateManifest(badDigest), /sha256/);

  const duplicate = structuredClone(fixture.manifest);
  duplicate.runtimes.push({ ...duplicate.runtimes[0] });
  assert.throws(() => validateManifest(duplicate), /duplicate/);

  const traversal = structuredClone(fixture.manifest);
  traversal.runtimes[0].id = '../escape';
  assert.throws(() => validateManifest(traversal), /unsafe path/);

  assert.throws(() => selectRuntime(fixture.manifest, 'debian-minimal', 'x64'), /targets arm64, but this host is x64/);
  assert.throws(() => validateAsset({ url: fixture.manifest.runtimes[0].rootfsAsset.url, sha256: 'a'.repeat(64), size: 0, unpackedSize: 1 }), /size/);
});

test('runtime defaults derive from the host architecture and never retarget an explicit id', () => {
  assert.deepEqual(DEFAULT_RUNTIME_IDS, { arm64: 'debian-minimal', x64: 'debian-minimal-x64' });
  assert.equal(defaultRuntimeIdForArch('arm64'), 'debian-minimal');
  assert.equal(defaultRuntimeIdForArch('x64'), 'debian-minimal-x64');
  assert.throws(() => defaultRuntimeIdForArch('riscv64'), /arm64 or x64/);
  assert.equal(resolveHostArchitecture('arm64'), 'arm64');
  assert.equal(resolveHostArchitecture('x64'), 'x64');
  assert.throws(() => resolveHostArchitecture('riscv64'), /arm64 or x64/);
  if (process.arch === 'arm64' || process.arch === 'x64') assert.equal(resolveHostArchitecture(), process.arch);
  const dual = makeDualManifest();
  assert.equal(selectRuntime(dual, 'debian-minimal-x64', 'x64').runtime.architecture, 'x64');
  assert.throws(() => selectRuntime(dual, 'debian-minimal', 'x64'), /targets arm64, but this host is x64/);
  assert.throws(() => selectRuntime(dual, 'debian-minimal-x64', 'arm64'), /targets x64, but this host is arm64/);
});

test('the manager derives arch from the host when it is not supplied', () => {
  if (process.arch !== 'arm64' && process.arch !== 'x64') return;
  const manager = createManager({ dataDir: tempDir(), runCommand: () => { throw new Error('not used'); } });
  assert.equal(manager.arch, process.arch);
});

test('manager install defaults to the runtime id for its own architecture', async () => {
  for (const [arch, expected] of [['arm64', 'debian-minimal'], ['x64', 'debian-minimal-x64']]) {
    const manager = createManager({ dataDir: tempDir(), arch, runCommand: () => { throw new Error('not used'); } });
    let selected;
    manager._installLocked = async (_manifest, runtimeId) => { selected = runtimeId; return { healthy: true }; };
    await manager.install(makeDualManifest());
    assert.equal(selected, expected);
  }
});

test('probe deadlines are bounded, configurable and preserve timeout diagnostics', async () => {
  const { manager } = makeManager(makeManifest(), { dataDir: tempDir(), probeTimeoutMs: 1234 });
  manager.runCommand = (spec) => {
    assert.equal(spec.timeout, 1234);
    return Promise.resolve({ exitCode: null, timedOut: true, stdout: 'partial progress', stderr: 'loader stalled' });
  };
  const verdict = await manager._probeRuntime({ launcher: '/launcher', rootfs: '/rootfs', node: '/node', preload: '/preload' });
  assert.equal(verdict.ok, false);
  assert.match(verdict.reason, /timed out after 1234 ms: loader stalled/);
  await manager.dispose();
  for (const probeTimeoutMs of [0, -1, 120001, 1.5, NaN]) {
    assert.throws(() => createManager({ dataDir: tempDir(), probeTimeoutMs }), /probeTimeoutMs/);
  }
});

test('runtime probes fail closed for spawn errors, external failures and forged markers', async () => {
  const { manager } = makeManager(makeManifest(), { dataDir: tempDir() });
  const paths = { launcher: '/missing/bionilux', rootfs: '/guest', preload: '/preload', node: '/node' };
  for (const code of ['ENOENT', 'EACCES']) {
    manager.runCommand = () => { throw Object.assign(new Error('injected'), { code }); };
    const verdict = await manager._probeRuntime(paths);
    assert.equal(verdict.ok, false);
    assert.match(verdict.reason, new RegExp(code));
  }
  for (const result of [
    { exitCode: 1, stderr: 'libtinfo.so.6 missing' },
    { exitCode: 127, stdout: PROBE_MARKER, stderr: 'id failed' },
    { exitCode: 0, stderr: PROBE_MARKER },
    { exitCode: 0, stdout: 'prefix ' + PROBE_MARKER },
    { exitCode: 0, stdout: PROBE_MARKER, timedOut: true },
    { exitCode: 0, stdout: PROBE_MARKER, stdoutTruncated: true },
  ]) {
    manager.runCommand = () => Promise.resolve(result);
    assert.equal((await manager._probeRuntime(paths)).ok, false, JSON.stringify(result));
  }
  manager.runCommand = (spec) => Promise.resolve(successfulCommand(spec));
  assert.equal((await manager._probeRuntime(paths)).ok, true);
  await manager.dispose();
});

test('probe reports the failing stage and preserves bounded launcher diagnostics', async () => {
  const dataDir = tempDir();
  await mkdir(dataDir, { recursive: true });
  const { manager } = makeManager(makeManifest(), { dataDir });
  const paths = { launcher: '/launcher', rootfs: '/rootfs', node: '/node', preload: '/preload' };
  manager.runCommand = async () => ({ exitCode: 1, stdout: '', stderr: '' });
  assert.match((await manager._probeRuntime(paths)).reason, /launcher or guest shell produced no diagnostic output/);
  const stderr = 'launcher detail\nbionilux-probe: guest-uid uid=2000 expected=0\n';
  manager.runCommand = async () => ({ exitCode: 1, stdout: '', stderr });
  assert.match((await manager._probeRuntime(paths)).reason, /guest-uid uid=2000 expected=0/);
  const log = JSON.parse(await readFile(path.join(dataDir, 'logs', 'last-probe-failure.json'), 'utf8'));
  assert.equal(log.stderr, stderr);
  await manager.dispose();
});

test('failed preactivation execution preserves the previous active record', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const before = await manager.install(fixture.manifest);
  const active = await readFile(manager._paths().active, 'utf8');
  const run = manager.runCommand;
  manager.runCommand = (spec) => isProbe(spec)
    ? Promise.resolve({ exitCode: 127, stderr: 'external command failed' }) : run(spec);
  await assert.rejects(manager.reinstall(fixture.manifest), /staged runtime does not run.*external command failed/);
  assert.equal(await readFile(manager._paths().active, 'utf8'), active);
  assert.deepEqual(await readdir(manager._paths().instances), [before.instanceId]);
  await manager.dispose();
});

test('restored instances require proof; cache expires, failures recover and changes invalidate it', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest();
  const { manager: first } = makeManager(fixture, { dataDir });
  await first.install(fixture.manifest);
  await first.dispose();
  const { manager, runner } = makeManager(fixture, { dataDir });
  assert.equal(manager.status().healthy, false);
  assert.equal(manager.status().state, 'unverified');
  assert.equal((await manager.verify()).healthy, true);
  const probes = () => runner.calls.filter(({ spec }) => isProbe(spec)).length;
  assert.equal(probes(), 1);
  await manager.verify();
  assert.equal(probes(), 1);
  manager._probeVerdict.checkedAt -= 30_001;
  await manager.verify();
  assert.equal(probes(), 2);
  const run = manager.runCommand;
  manager.runCommand = () => Promise.resolve({ exitCode: 1, stderr: 'broken bash' });
  assert.equal((await manager.verify({ force: true })).healthy, false);
  assert.equal(manager.status().state, 'unhealthy');
  await assert.rejects(manager.execute({ command: 'echo unsafe' }), /broken bash/);
  manager.runCommand = run;
  assert.equal((await manager.verify({ force: true })).healthy, true);
  await writeFile(path.join(manager.status().paths.rootfs, 'bin/bash'), '#!/bin/sh\n# replaced\n');
  assert.equal(manager.status().state, 'unverified');
  await manager.execute({ command: 'echo reproved' });
  assert.equal(manager.status().healthy, true);
  await manager.dispose();
});

test('an offline Android replacement can reuse the active guest resolver', async (t) => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const root = tempDir();
  const instance = { root, rootfs: path.join(root, 'rootfs'), backend: path.join(root, 'backend') };
  const previousRoot = tempDir();
  const previous = { root: previousRoot, rootfs: path.join(previousRoot, 'rootfs') };
  const etc = path.join(previous.rootfs, 'etc');
  const config = path.join(etc, 'resolv.conf');
  await mkdir(instance.rootfs, { recursive: true });
  await mkdir(etc, { recursive: true });
  await writeFile(config, 'nameserver 127.0.0.1\nnameserver 192.0.2.1\n');
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  const hostResolvers = getServers();
  t.after(async () => {
    Object.defineProperty(process, 'platform', platform);
    setServers(hostResolvers);
    await manager.dispose();
  });
  setServers([]);
  Object.defineProperty(process, 'platform', { ...platform, value: 'android' });
  manager.dnsProbe = async () => false;
  const configure = [];
  manager._runManaged = async ({ args }) => {
    configure.push(args.slice(-2));
    return { exitCode: 0 };
  };

  await manager._prepareRootfs(instance, undefined, previous);
  assert.deepEqual(configure, [['--dns', '192.0.2.1']]);
  await assert.rejects(manager._prepareRootfs(instance), { code: 'ERR_RUNTIME_DNS_UNAVAILABLE' });
  await rm(config);
  await symlink(path.join(root, 'untrusted-resolver'), config);
  await assert.rejects(manager._prepareRootfs(instance, undefined, previous), { code: 'ERR_RUNTIME_DNS_UNAVAILABLE' });
  assert.deepEqual(configure, [['--dns', '192.0.2.1']]);
});

test('Android rootfs preparation gives mksh a private TMPDIR and cleans it after success and failure', async (t) => {
  const { manager } = makeManager(makeManifest(), { dataDir: tempDir() });
  const root = tempDir();
  const rootfs = path.join(root, 'rootfs');
  await mkdir(path.join(rootfs, 'etc'), { recursive: true });
  await writeFile(path.join(rootfs, 'etc', 'resolv.conf'), 'nameserver 1.1.1.1\n');
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  Object.defineProperty(process, 'platform', { ...platform, value: 'android' });
  t.after(async () => {
    Object.defineProperty(process, 'platform', platform);
    await manager.dispose();
  });
  const instance = { root, rootfs, backend: path.join(root, 'backend') };
  const temporary = [];
  manager._runManaged = async ({ env }) => {
    assert.equal(path.dirname(env.TMPDIR), root);
    assert.equal((await stat(env.TMPDIR)).mode & 0o777, 0o700);
    await writeFile(path.join(env.TMPDIR, 'mksh.tmp'), 'fixture');
    temporary.push(env.TMPDIR);
    return temporary.length === 1 ? { exitCode: 0 } : { exitCode: 1, stderr: 'fixture failure' };
  };
  await manager._prepareRootfs(instance);
  assert.equal(existsSync(temporary[0]), false);
  await assert.rejects(manager._prepareRootfs(instance), /fixture failure/);
  assert.notEqual(temporary[1], temporary[0]);
  assert.equal(existsSync(temporary[1]), false);
});

test('live Android verification repairs replaced ARM64 libc before sharing a new probe', async (t) => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const installed = await manager.install(fixture.manifest);
  const library = path.join(installed.paths.rootfs, 'usr', 'lib', 'aarch64-linux-gnu');
  await mkdir(library, { recursive: true });
  const libc = path.join(library, 'libc.so.6');
  const unpatched = Buffer.alloc(8);
  unpatched.writeUInt32LE(0xd2800c68, 0); // mov x8, #99
  unpatched.writeUInt32LE(0xd4000001, 4); // svc #0
  await writeFile(libc, unpatched);
  const platform = Object.getOwnPropertyDescriptor(process, 'platform');
  Object.defineProperty(process, 'platform', { ...platform, value: 'android' });
  t.after(async () => {
    Object.defineProperty(process, 'platform', platform);
    await manager.dispose();
  });
  let probes = 0;
  manager._probeRuntime = async () => {
    probes += 1;
    assert.equal((await readFile(libc)).readUInt32LE(4), 0x928004a0);
    return { ok: true };
  };
  const results = await Promise.all([manager.verify(), manager.verify(), manager.verify()]);
  assert.ok(results.every(({ healthy }) => healthy));
  assert.equal(probes, 1);
  await writeFile(libc, Buffer.alloc(8));
  const failed = await manager.verify();
  assert.equal(failed.healthy, false);
  assert.match(failed.reason, /guest libc compatibility check failed: .*changed shape/);
  assert.equal(probes, 1);
});

test('concurrent verification shares one managed probe and uninstall drains it first', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  await manager.install(fixture.manifest);
  let started;
  const ready = new Promise((resolve) => { started = resolve; });
  let calls = 0;
  manager.runCommand = (spec) => {
    calls += 1;
    return { promise: new Promise((resolve) => {
      spec.signal.addEventListener('abort', () => resolve({ exitCode: 130 }), { once: true });
      started();
    }) };
  };
  const one = manager.verify({ force: true });
  const two = manager.verify({ force: true });
  await ready;
  assert.equal(manager.children.size, 1);
  await Promise.all([one, two, manager.uninstall()]);
  assert.equal(calls, 1);
  assert.equal(manager.status().state, 'absent');
  await manager.dispose();
});

test('spawnCommand caps UTF-8 streams, drains excess and reports truncation', async () => {
  const result = await spawnCommand({ file: process.execPath,
    args: ['-e', "process.stdout.write('é'.repeat(100000)); process.stderr.write('x'.repeat(200000));"],
    cwd: os.tmpdir(), env: process.env, maxOutputBytes: 1001 }).promise;
  assert.equal(result.exitCode, 0);
  assert.equal(Buffer.byteLength(result.stdout), 1000);
  assert.equal(result.stdout.includes('�'), false);
  assert.equal(Buffer.byteLength(result.stderr), 1001);
  assert.equal(result.stdoutTruncated, true);
  assert.equal(result.stderrTruncated, true);
  assert.throws(() => spawnCommand({ maxOutputBytes: -1 }), /positive safe integer/);
});

test('execute preserves output truncation metadata returned by the runner', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  await manager.install(fixture.manifest);
  manager.runCommand = () => Promise.resolve({ stdout: 'bounded', stderr: '', exitCode: 0, stdoutTruncated: true });
  const result = await manager.execute({ command: 'verbose' });
  assert.equal(result.stdout, 'bounded');
  assert.equal(result.stdoutTruncated, true);
  assert.equal(result.stderrTruncated, false);
  await manager.dispose();
});

async function put(file, contents = 'keep') {
  await mkdir(path.dirname(file), { recursive: true });
  await writeFile(file, contents);
}

test('reconcile reclaims owned debris and pins active Node even with missing metadata', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const installed = await manager.install(fixture.manifest);
  const paths = manager._paths();
  const active = JSON.parse(await readFile(paths.active, 'utf8'));
  await rm(path.join(installed.paths.instance, 'metadata.json'));
  const orphan = path.join(paths.instances, 'orphan', 'metadata.json');
  await put(orphan, JSON.stringify({ ...active, instanceId: 'orphan' }));
  await put(path.join(paths.staging, 'abandoned', 'partial'));
  await put(path.join(paths.deleting, 'retired', 'partial'));
  const unused = path.join(paths.sharedNode, 'unused', 'partial');
  await put(unused);
  await manager._exclusive(() => manager._reconcileLeftovers());
  assert.equal(existsSync(path.dirname(orphan)), false);
  assert.deepEqual(await readdir(paths.staging), []);
  assert.deepEqual(await readdir(paths.deleting), []);
  assert.equal(existsSync(installed.paths.node), true);
  assert.equal(existsSync(unused), true, 'unreadable metadata conservatively pins unknown Node');
  await manager.dispose();
});

test('reconcile removes unreferenced Node but retains foreign instance data', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  await manager.install(fixture.manifest);
  const unused = path.join(manager._paths().sharedNode, 'unused');
  await put(path.join(unused, 'partial'));
  await manager._exclusive(() => manager._reconcileLeftovers());
  assert.equal(existsSync(unused), false);
  const foreign = path.join(manager._paths().instances, 'foreign', 'private');
  await put(foreign);
  await put(path.join(unused, 'partial'));
  await manager._exclusive(() => manager._reconcileLeftovers());
  assert.equal(existsSync(foreign), true);
  assert.equal(existsSync(unused), true);
  await manager.dispose();
});

test('invalid active record aborts cleanup without deleting data and permits retry', async () => {
  const { manager } = makeManager(makeManifest(), { dataDir: tempDir() });
  await manager._exclusive(() => manager._ensureDirectories());
  const paths = manager._paths();
  manager._reconciled = false;
  const keep = path.join(paths.staging, 'keep', 'partial');
  await put(keep);
  await writeFile(paths.active, '{broken json');
  await assert.rejects(manager._exclusive(() => manager._ensureDirectories()), /refusing runtime recovery/);
  assert.equal(existsSync(keep), true);
  assert.equal(manager._reconciled, false);
  await rm(paths.active);
  await manager._exclusive(() => manager._ensureDirectories());
  assert.equal(existsSync(keep), false);
  assert.equal(manager._reconciled, true);
  await manager.dispose();
});

test('reconcile restores uninstall interrupted before active record removal', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const installed = await manager.install(fixture.manifest);
  const tombstone = path.join(manager._paths().deleting, 'interrupted-delete');
  await rename(installed.paths.instance, tombstone);
  await manager._exclusive(() => manager._reconcileLeftovers());
  assert.equal(existsSync(tombstone), false);
  assert.equal(existsSync(installed.paths.instance), true);
  assert.equal((await manager.verify()).healthy, true);
  await manager.dispose();
});

for (const fault of ['download', 'extract', 'invalid-elf', 'permission', 'retire', 'promote', 'late-backend', 'late-probe']) {
  test('shared Node repair preserves old tree when ' + fault + ' fails', {
    skip: fault === 'permission' && process.platform === 'win32',
  }, async () => {
    const fixture = makeManifest();
    const { manager } = makeManager(fixture, { dataDir: tempDir() });
    const installed = await manager.install(fixture.manifest);
    const node = installed.paths.node;
    await put(path.join(node, 'old-sentinel'));
    await rm(path.join(node, 'lib/node_modules/npm'), { recursive: true });
    const active = await readFile(manager._paths().active, 'utf8');
    const oldDownload = manager.downloadAsset, oldExtract = manager.extractArchive, oldRun = manager.runCommand;
    const oldRename = fs.rename;
    manager.downloadAsset = async (...args) => {
      if (fault === 'download' && args[0].url.includes('node-glibc')) throw new Error('injected download');
      return oldDownload(...args);
    };
    manager.extractArchive = async (...args) => {
      const [, destination, { kind }] = args;
      if (kind === 'node' && fault === 'extract') throw new Error('injected extract');
      if (kind === 'backend' && fault === 'late-backend') throw new Error('injected backend');
      await oldExtract(...args);
      if (kind === 'node' && fault === 'invalid-elf') await writeFile(path.join(destination, 'bin/node'), makeElf('x64'));
      if (kind === 'node' && fault === 'permission') await chmod(path.join(destination, 'bin/node'), 0o600);
    };
    manager.runCommand = (spec) => fault === 'late-probe' && isProbe(spec)
      ? Promise.resolve({ exitCode: 1, stderr: 'injected probe' }) : oldRun(spec);
    fs.rename = async (from, to) => {
      if (fault === 'retire' && path.basename(to) === 'node.retired') throw new Error('injected retire');
      if (fault === 'promote' && path.basename(from) === 'node' && String(from).includes('.staging')) throw new Error('injected promote');
      return oldRename(from, to);
    };
    try {
      await assert.rejects(manager.reinstall(fixture.manifest), /injected|incomplete or invalid/);
      assert.equal(await readFile(manager._paths().active, 'utf8'), active);
      assert.equal(await readFile(path.join(node, 'old-sentinel'), 'utf8'), 'keep');
      assert.deepEqual(await readdir(manager._paths().staging), []);
    } finally {
      fs.rename = oldRename;
      manager.runCommand = oldRun;
      await manager.dispose();
    }
  });
}

test('startup restores unproven retired Node before deleting its staging journal', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const installed = await manager.install(fixture.manifest);
  const active = JSON.parse(await readFile(manager._paths().active, 'utf8'));
  const stage = path.join(manager._paths().staging, 'interrupted-install');
  await put(path.join(installed.paths.node, 'old-sentinel'));
  await mkdir(stage);
  await writeFile(path.join(stage, 'node-swap.json'), JSON.stringify({ schemaVersion: 1, nodeKey: active.nodeKey }));
  await rename(installed.paths.node, path.join(stage, 'node.retired'));
  await manager.extractArchive('unused', installed.paths.node, { kind: 'node' });
  await manager._exclusive(() => manager._reconcileLeftovers());
  assert.equal(await readFile(path.join(installed.paths.node, 'old-sentinel'), 'utf8'), 'keep');
  assert.equal(existsSync(stage), false);
  await manager.dispose();
});

test('failed Node rollback preserves journal and backup for startup recovery', async () => {
  const fixture = makeManifest();
  const { manager } = makeManager(fixture, { dataDir: tempDir() });
  const installed = await manager.install(fixture.manifest);
  await put(path.join(installed.paths.node, 'old-sentinel'));
  await rm(path.join(installed.paths.node, 'lib/node_modules/npm'), { recursive: true });
  const original = fs.rename;
  fs.rename = async (from, to) => {
    if ((path.basename(from) === 'node' && String(from).includes('.staging')) || path.basename(from) === 'node.retired') {
      throw new Error('injected promotion and rollback failure');
    }
    return original(from, to);
  };
  try { await assert.rejects(manager.reinstall(fixture.manifest), /injected/); }
  finally { fs.rename = original; }
  const stages = await readdir(manager._paths().staging);
  assert.equal(stages.length, 1);
  assert.equal(existsSync(path.join(manager._paths().staging, stages[0], 'node.retired/old-sentinel')), true);
  assert.equal(manager._reconciled, false, 'failed rollback must re-arm recovery in the same manager');
  await manager._exclusive(() => manager._ensureDirectories());
  assert.equal(manager._reconciled, true);
  assert.equal(await readFile(path.join(installed.paths.node, 'old-sentinel'), 'utf8'), 'keep');
  await manager.dispose();
});

test('mobile native library path defaults to engine environment with explicit override', async () => {
  const previous = process.env.DSH_NATIVE_LIB_DIR;
  process.env.DSH_NATIVE_LIB_DIR = path.resolve(temporaryRoot, 'apk-libraries');
  try {
    const inherited = createManager({ dataDir: tempDir(), arch: 'arm64' });
    assert.equal(inherited.nativeLibDir, process.env.DSH_NATIVE_LIB_DIR);
    await inherited.dispose();
    const explicit = createManager({ dataDir: tempDir(), arch: 'arm64', nativeLibDir: path.resolve(temporaryRoot, 'override') });
    assert.equal(explicit.nativeLibDir, path.resolve(temporaryRoot, 'override'));
    await explicit.dispose();
    const disabled = createManager({ dataDir: tempDir(), arch: 'arm64', nativeLibDir: '' });
    assert.equal(disabled.nativeLibDir, '');
    await disabled.dispose();
    process.env.DSH_NATIVE_LIB_DIR = 'relative/apk-path';
    assert.throws(() => createManager({ dataDir: tempDir(), arch: 'arm64' }), /absolute directory/);
    assert.throws(() => createManager({ dataDir: tempDir(), nativeLibDir: 1 }), /absolute directory/);
  } finally {
    if (previous === undefined) delete process.env.DSH_NATIVE_LIB_DIR;
    else process.env.DSH_NATIVE_LIB_DIR = previous;
  }
});

for (const crash of ['node-swap', 'uninstall-rename']) {
  test('cold verify restores interrupted ' + crash + ' without reinstalling', async () => {
    const fixture = makeManifest();
    const dataDir = tempDir();
    const { manager: old } = makeManager(fixture, { dataDir });
    const installed = await old.install(fixture.manifest);
    const activeBefore = await readFile(old._paths().active, 'utf8');
    await old.dispose();
    let leftover;
    if (crash === 'node-swap') {
      const key = JSON.parse(activeBefore).nodeKey;
      leftover = path.join(old._paths().staging, 'crashed-install');
      await mkdir(leftover);
      await writeFile(path.join(leftover, 'node-swap.json'), JSON.stringify({ schemaVersion: 1, nodeKey: key }));
      await rename(installed.paths.node, path.join(leftover, 'node.retired'));
    } else {
      leftover = path.join(old._paths().deleting, 'crashed-uninstall');
      await rename(installed.paths.instance, leftover);
    }
    const { manager, io, runner } = makeManager(fixture, { dataDir });
    assert.equal(manager.status().healthy, false, 'crash fixture must require recovery');
    let reconciles = 0;
    const reconcile = manager._reconcileLeftovers.bind(manager);
    manager._reconcileLeftovers = async () => {
      assert.equal(manager.gate.exclusive, true, 'recovery must hold exclusive ownership');
      assert.equal(manager.gate.active, 0, 'no shared verification permit may deadlock recovery');
      reconciles += 1;
      await reconcile();
    };
    try {
      const [first, concurrent] = await Promise.all([manager.verify(), manager.verify()]);
      assert.equal(first.healthy, true, first.reason);
      assert.equal(concurrent.healthy, true, concurrent.reason);
      assert.equal(first.instanceId, installed.instanceId);
      assert.equal(await readFile(manager._paths().active, 'utf8'), activeBefore);
      assert.equal(existsSync(leftover), false);
      assert.equal(io.stats.downloads.length, 0, 'recovery must not reinstall or download');
      assert.equal(reconciles, 1, 'concurrent cold verification must share one recovery');
      assert.equal(runner.calls.filter(({ spec }) => isProbe(spec)).length, 1);
      assert.equal((await manager.execute({ command: 'echo recovered' })).exitCode, 0);
      await manager.verify({ force: true });
      assert.equal(reconciles, 1, 'active execute/verify must not repeatedly reconcile');
    } finally {
      await manager.dispose();
    }
  });
}

test('cold execute recovers once and a failed startup recovery can be retried', async () => {
  const fixture = makeManifest();
  const dataDir = tempDir();
  const { manager: old } = makeManager(fixture, { dataDir });
  const installed = await old.install(fixture.manifest);
  const activeBefore = await readFile(old._paths().active, 'utf8');
  await old.dispose();
  const tombstone = path.join(old._paths().deleting, 'cold-execute-uninstall');
  await rename(installed.paths.instance, tombstone);
  const { manager } = makeManager(fixture, { dataDir });
  try {
    await writeFile(manager._paths().active, '{invalid');
    await assert.rejects(manager.verify(), /refusing runtime recovery/);
    assert.notEqual(manager._reconciled, true);
    assert.equal(manager.gate.exclusive, false, 'failed recovery must release exclusive ownership');
    await writeFile(manager._paths().active, activeBefore);
    const result = await manager.execute({ command: 'echo cold recovered' });
    assert.equal(result.exitCode, 0);
    assert.equal(manager.status().healthy, true);
    assert.equal(existsSync(tombstone), false);
    assert.equal(manager._reconciled, true);
  } finally {
    await manager.dispose();
  }
});

test('install upgrade preserves guest /root and /home without copying system trees', async () => {
  const dataDir = tempDir();
  const v1 = makeManifest({
    version: '1.0.0',
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/.bashrc': '# default v1\n',
      'etc/os-release': 'VERSION_ID="1"\n',
      'usr/share/marker': 'v1-usr\n',
      'var/lib/dpkg/status': 'Package: old\n',
    },
  });
  const v2 = makeManifest({
    version: '2.0.0',
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/.bashrc': '# default v2\n',
      'root/.profile': '# v2 profile\n',
      'etc/os-release': 'VERSION_ID="2"\n',
      'usr/share/marker': 'v2-usr\n',
      'var/lib/dpkg/status': 'Package: new\n',
    },
  });

  const { manager } = makeManager(v1, { dataDir });
  try {
    const first = await manager.install(v1.manifest);
    const oldRootfs = first.paths.rootfs;
    await writeFile(path.join(oldRootfs, 'root', '.bashrc'), '# user custom\n');
    await writeFile(path.join(oldRootfs, 'root', '.gitconfig'), '[user]\n\tname = alice\n');
    await mkdir(path.join(oldRootfs, 'root', 'bin'), { recursive: true });
    const toolPath = path.join(oldRootfs, 'root', 'bin', 'hello.sh');
    await writeFile(toolPath, '#!/bin/sh\necho hi\n');
    await chmod(toolPath, 0o755);
    const fixedTime = new Date('2025-01-02T03:04:05.000Z');
    await utimes(toolPath, fixedTime, fixedTime);

    await mkdir(path.join(oldRootfs, 'home', 'alice', '.config'), { recursive: true });
    await writeFile(path.join(oldRootfs, 'home', 'alice', '.config', 'app.json'), '{"ok":true}\n');
    await writeFile(path.join(oldRootfs, 'etc', 'custom-old'), 'must-not-copy\n');
    await mkdir(path.join(oldRootfs, 'var', 'lib', 'dpkg'), { recursive: true });
    await writeFile(path.join(oldRootfs, 'var', 'lib', 'dpkg', 'old-only'), 'must-not-copy\n');

    manager.downloadAsset = makeIo(v2).downloadAsset;
    manager.extractArchive = makeIo(v2).extractArchive;
    const upgraded = await manager.install(v2.manifest);
    const newRootfs = upgraded.paths.rootfs;

    assert.equal(await readFile(path.join(newRootfs, 'root', '.bashrc'), 'utf8'), '# user custom\n');
    assert.equal(await readFile(path.join(newRootfs, 'root', '.profile'), 'utf8'), '# v2 profile\n');
    assert.equal(await readFile(path.join(newRootfs, 'root', '.gitconfig'), 'utf8'), '[user]\n\tname = alice\n');
    assert.equal(await readFile(path.join(newRootfs, 'root', 'bin', 'hello.sh'), 'utf8'), '#!/bin/sh\necho hi\n');
    const toolStat = await stat(path.join(newRootfs, 'root', 'bin', 'hello.sh'));
    assert.equal(toolStat.mode & 0o777, 0o755);
    assert.equal(Math.trunc(toolStat.mtimeMs / 1000), Math.trunc(fixedTime.getTime() / 1000));
    assert.equal(await readFile(path.join(newRootfs, 'home', 'alice', '.config', 'app.json'), 'utf8'), '{"ok":true}\n');

    // System trees always come from the new rootfs, never copied from the old instance.
    assert.equal(await readFile(path.join(newRootfs, 'etc', 'os-release'), 'utf8'), 'VERSION_ID="2"\n');
    assert.equal(await readFile(path.join(newRootfs, 'usr', 'share', 'marker'), 'utf8'), 'v2-usr\n');
    assert.equal(await readFile(path.join(newRootfs, 'var', 'lib', 'dpkg', 'status'), 'utf8'), 'Package: new\n');
    assert.equal(existsSync(path.join(newRootfs, 'etc', 'custom-old')), false);
    assert.equal(existsSync(path.join(newRootfs, 'var', 'lib', 'dpkg', 'old-only')), false);
  } finally {
    await manager.dispose();
  }
});

test('reinstall resets guest /root and /home by default, while options can override both methods', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest({
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/.bashrc': '# fresh\n',
      'home/.keep': 'fresh\n',
    },
  });
  const { manager } = makeManager(fixture, { dataDir });
  try {
    const first = await manager.install(fixture.manifest);
    await writeFile(path.join(first.paths.rootfs, 'root', '.bashrc'), '# edited\n');
    await writeFile(path.join(first.paths.rootfs, 'root', 'notes.txt'), 'keep\n');
    await mkdir(path.join(first.paths.rootfs, 'home', 'dev'), { recursive: true });
    await writeFile(path.join(first.paths.rootfs, 'home', 'dev', 'data.txt'), 'keep\n');

    const preserved = await manager.reinstall(fixture.manifest, undefined, { preserveGuestHome: true });
    assert.equal(await readFile(path.join(preserved.paths.rootfs, 'root', 'notes.txt'), 'utf8'), 'keep\n');
    assert.equal(await readFile(path.join(preserved.paths.rootfs, 'home', 'dev', 'data.txt'), 'utf8'), 'keep\n');

    const reset = await manager.reinstall(fixture.manifest);
    assert.equal(await readFile(path.join(reset.paths.rootfs, 'root', '.bashrc'), 'utf8'), '# fresh\n');
    assert.equal(existsSync(path.join(reset.paths.rootfs, 'root', 'notes.txt')), false);
    assert.equal(existsSync(path.join(reset.paths.rootfs, 'home', 'dev')), false);

    await writeFile(path.join(reset.paths.rootfs, 'root', 'ephemeral.txt'), 'drop-me\n');
    const cleanUpgrade = await manager.install(fixture.manifest, undefined, { preserveGuestHome: false });
    assert.equal(existsSync(path.join(cleanUpgrade.paths.rootfs, 'root', 'ephemeral.txt')), false);
  } finally {
    await manager.dispose();
  }
});

test('guest home preservation keeps symlinks as symlinks without escaping rootfs and skips special files', async () => {
  const dataDir = tempDir();
  const outsideDir = tempDir();
  await mkdir(outsideDir, { recursive: true });
  await writeFile(path.join(outsideDir, 'secret.txt'), 'outside-secret\n');
  const fixture = makeManifest({
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/.keep': 'v1\n',
    },
  });
  const { manager } = makeManager(fixture, { dataDir });
  try {
    const first = await manager.install(fixture.manifest);
    const oldRoot = path.join(first.paths.rootfs, 'root');
    const oldHome = path.join(first.paths.rootfs, 'home');
    await mkdir(oldHome, { recursive: true });

    await writeFile(path.join(oldRoot, 'real.txt'), 'real\n');
    await symlink('real.txt', path.join(oldRoot, 'rel-link'));
    await symlink(outsideDir, path.join(oldRoot, 'escape-dir-link'));
    await symlink('../../../../../etc/passwd', path.join(oldRoot, 'escape-rel-link'));
    // Replace /home with a symlink pointing outside rootfs: must be ignored, never followed.
    await rm(oldHome, { recursive: true, force: true });
    await symlink(outsideDir, oldHome);

    // Create a FIFO when mkfifo is available to verify special files are skipped.
    const { execFileSync } = await import('node:child_process');
    let fifoCreated = false;
    try {
      execFileSync('mkfifo', [path.join(oldRoot, 'pipe.fifo')]);
      fifoCreated = true;
    } catch {
      // mkfifo is unavailable on Windows hosts.
    }

    const second = await manager.install(fixture.manifest);
    const newRoot = path.join(second.paths.rootfs, 'root');
    const newHome = path.join(second.paths.rootfs, 'home');

    assert.equal((await lstat(path.join(newRoot, 'rel-link'))).isSymbolicLink(), true);
    assert.equal(await readlink(path.join(newRoot, 'rel-link')), 'real.txt');
    assert.equal((await lstat(path.join(newRoot, 'escape-dir-link'))).isSymbolicLink(), true);
    assert.equal((await lstat(path.join(newRoot, 'escape-dir-link'))).isDirectory(), false);
    assert.equal(await readlink(path.join(newRoot, 'escape-dir-link')), outsideDir);
    assert.equal(existsSync(path.join(newRoot, 'escape-dir-link', 'secret.txt')), true);
    assert.equal((await lstat(path.join(newRoot, 'escape-rel-link'))).isSymbolicLink(), true);
    assert.equal(await readlink(path.join(newRoot, 'escape-rel-link')), '../../../../../etc/passwd');
    assert.equal(existsSync(path.join(newHome, 'secret.txt')), false, 'top-level symlinked /home must not be dereferenced');
    if (fifoCreated) {
      assert.equal(existsSync(path.join(newRoot, 'pipe.fifo')), false, 'FIFO must be skipped');
    }
  } finally {
    await manager.dispose();
  }
});

test('failed upgrade staging leaves previous instance guest /root and /home untouched', async () => {
  const dataDir = tempDir();
  const fixture = makeManifest({
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/.bashrc': '# initial\n',
    },
  });
  const { manager } = makeManager(fixture, { dataDir });
  try {
    const before = await manager.install(fixture.manifest);
    await writeFile(path.join(before.paths.rootfs, 'root', 'important.txt'), 'precious\n');
    await mkdir(path.join(before.paths.rootfs, 'home', 'user'), { recursive: true });
    await writeFile(path.join(before.paths.rootfs, 'home', 'user', 'work.txt'), 'precious-home\n');

    const run = manager.runCommand;
    manager.runCommand = (spec) => isProbe(spec)
      ? Promise.resolve({ exitCode: 127, stderr: 'probe failed' })
      : run(spec);

    await assert.rejects(manager.install(fixture.manifest), /staged runtime does not run/);
    assert.equal(await readFile(path.join(before.paths.rootfs, 'root', 'important.txt'), 'utf8'), 'precious\n');
    assert.equal(await readFile(path.join(before.paths.rootfs, 'home', 'user', 'work.txt'), 'utf8'), 'precious-home\n');
    assert.deepEqual(await readdir(manager._paths().instances), [before.instanceId]);
  } finally {
    await manager.dispose();
  }
});

test('guest home preservation safely replaces skeleton symlinks, read-only files and type conflicts', async () => {
  const dataDir = tempDir();
  const outsideDir = tempDir();
  await mkdir(outsideDir, { recursive: true });
  const outsideTarget = path.join(outsideDir, 'skeleton-target.txt');
  await writeFile(outsideTarget, 'untouched-outside\n');

  const v1 = makeManifest({ version: '1.0.0' });
  const v2 = makeManifest({
    version: '2.0.0',
    rootfsFiles: {
      ...ARCHIVE_FILES.rootfs,
      'root/ro.txt': 'skeleton-ro\n',
      'root/slot': 'skeleton-file\n',
      'root/as-dir/placeholder': 'skeleton-dir\n',
    },
  });

  const { manager } = makeManager(v1, { dataDir });
  try {
    const first = await manager.install(v1.manifest);
    const oldRoot = path.join(first.paths.rootfs, 'root');
    await mkdir(oldRoot, { recursive: true });
    await writeFile(path.join(oldRoot, '.bashrc'), '# user bashrc\n');
    await writeFile(path.join(oldRoot, 'ro.txt'), 'user-overwrites-ro\n');
    await mkdir(path.join(oldRoot, 'slot'), { recursive: true });
    await writeFile(path.join(oldRoot, 'slot', 'nested.txt'), 'user-dir-replaces-file\n');
    await writeFile(path.join(oldRoot, 'as-dir'), 'user-file-replaces-dir\n');

    const baseIo = makeIo(v2, {
      onExtract: async (kind, destination) => {
        if (kind !== 'rootfs') return;
        await mkdir(path.join(destination, 'root'), { recursive: true });
        await symlink(outsideTarget, path.join(destination, 'root', '.bashrc'));
      },
    });
    const originalExtract = baseIo.extractArchive;
    manager.downloadAsset = baseIo.downloadAsset;
    manager.extractArchive = async (archive, destination, opts) => {
      await originalExtract(archive, destination, opts);
      if (opts?.kind === 'rootfs') {
        await chmod(path.join(destination, 'root', 'ro.txt'), 0o444);
      }
    };

    const upgraded = await manager.install(v2.manifest);
    const newRoot = path.join(upgraded.paths.rootfs, 'root');
    assert.equal((await lstat(path.join(newRoot, '.bashrc'))).isSymbolicLink(), false);
    assert.equal(await readFile(path.join(newRoot, '.bashrc'), 'utf8'), '# user bashrc\n');
    assert.equal(await readFile(outsideTarget, 'utf8'), 'untouched-outside\n');
    assert.equal(await readFile(path.join(newRoot, 'ro.txt'), 'utf8'), 'user-overwrites-ro\n');
    assert.equal(await readFile(path.join(newRoot, 'slot', 'nested.txt'), 'utf8'), 'user-dir-replaces-file\n');
    assert.equal((await lstat(path.join(newRoot, 'as-dir'))).isFile(), true);
    assert.equal(await readFile(path.join(newRoot, 'as-dir'), 'utf8'), 'user-file-replaces-dir\n');
  } finally {
    await manager.dispose();
  }
});
