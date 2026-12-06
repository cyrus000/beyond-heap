'use strict';

const os = require('node:os');
const { spawnSync } = require('node:child_process');
const { performance } = require('node:perf_hooks');
const { BeyondMap } = require('..');
const MegaHash = require('megahash');

function option(name, fallback) {
  const index = process.argv.indexOf(`--${name}`);
  return index === -1 ? fallback : Number(process.argv[index + 1]);
}

const size = option('size', 250_000);
const iterations = option('iterations', 5);
if (![size, iterations].every(Number.isSafeInteger) || size < 1 || iterations < 1) {
  throw new Error('size and iterations must be positive integers');
}

function keyFor(workload, index) {
  if (workload === 'nonAsciiShort') return `é${index.toString(36)}`;
  return `tenant/record/${String(index).padStart(12, '0')}/metadata`;
}

function collectGarbage() {
  if (global.gc) global.gc();
}

function runWorker(workload, kind) {
  collectGarbage();
  const rssBefore = process.memoryUsage().rss;
  const store = kind === 'BeyondHeap' ? new BeyondMap() : new MegaHash();
  const value = Buffer.from([0x5a]);

  const insertStart = performance.now();
  for (let i = 0; i < size; i++) store.set(keyFor(workload, i), value);
  const insertMs = performance.now() - insertStart;
  collectGarbage();
  const rssAfterInsert = process.memoryUsage().rss;

  let checksum = 0;
  const lookupStart = performance.now();
  for (let i = 0; i < size; i++) {
    const result = store.get(keyFor(workload, i));
    if (result !== undefined) checksum += result.length;
  }
  const lookupMs = performance.now() - lookupStart;
  if (checksum !== size) throw new Error(`${workload} lookup checksum mismatch`);

  const result = {
    insertOpsPerSecond: Math.round(size * 1000 / insertMs),
    lookupOpsPerSecond: Math.round(size * 1000 / lookupMs),
    rssDeltaBytes: rssAfterInsert - rssBefore,
  };
  if (kind === 'BeyondHeap') store.close();
  else store.clear();
  return result;
}

if (process.argv.includes('--worker')) {
  const workload = process.argv[process.argv.indexOf('--workload') + 1];
  const kind = process.argv[process.argv.indexOf('--kind') + 1];
  console.log(JSON.stringify(runWorker(workload, kind)));
} else {
  function benchmark(workload, kind) {
    const samples = [];
    for (let run = 0; run <= iterations; run++) {
      const child = spawnSync(process.execPath, [
        '--expose-gc',
        __filename,
        '--worker',
        '--workload', workload,
        '--kind', kind,
        '--size', String(size),
      ], { encoding: 'utf8' });
      if (child.status !== 0) {
        throw new Error(child.stderr || `worker failed with status ${child.status}`);
      }
      if (run > 0) samples.push(JSON.parse(child.stdout));
    }
    const median = (field) => samples.map((sample) => sample[field])
      .sort((a, b) => a - b)[Math.floor(samples.length / 2)];
    return {
      insertOpsPerSecond: Math.round(median('insertOpsPerSecond')),
      lookupOpsPerSecond: Math.round(median('lookupOpsPerSecond')),
      rssDeltaBytes: Math.round(median('rssDeltaBytes')),
    };
  }

  const results = {};
  for (const workload of ['nonAsciiShort', 'long']) {
    results[workload] = {
      BeyondHeap: benchmark(workload, 'BeyondHeap'),
      MegaHash: benchmark(workload, 'MegaHash'),
    };
  }
  console.log(JSON.stringify({
    benchmark: 'compact-key-fallback',
    size,
    measuredIterations: iterations,
    warmupIterations: 1,
    runtime: process.version,
    platform: `${process.platform}-${process.arch}`,
    cpu: os.cpus()[0]?.model,
    megahashVersion: require('megahash/package.json').version,
    keyShapes: {
      nonAsciiShort: 'UTF-8 keys with 2-byte é prefix; compact ASCII encoding fallback',
      long: '35-byte tenant/record/.../metadata keys; heap-backed fallback',
    },
    value: 'shared one-byte Buffer input, copied into each map',
    results,
  }, null, 2));
}
