'use strict';

const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
const { performance } = require('node:perf_hooks');
const { BeyondMap } = require('..');
const MegaHash = require('megahash');

function option(name, fallback) {
  const index = process.argv.indexOf(`--${name}`);
  return index === -1 ? fallback : Number(process.argv[index + 1]);
}

const size = option('size', 250_000);
const iterations = option('iterations', 3);
if (![size, iterations].every(Number.isSafeInteger) || size < 1 || iterations < 1) {
  throw new Error('size and iterations must be positive integers');
}

function keyFor(workload, index) {
  return workload === 'ideal' ? index.toString(36) : String(index);
}

function valueFor(workload, index) {
  if (workload === 'ideal') return 'Z';
  return 'b66f91437d85f726506c3e14b56b3ef474f9e8e5af623f110775d999cc3a46150e20d307201d696a40fe39347576d51d229e8661cef8aa70aa6d45d5b3e49aef'
    .substring(index % 32);
}

function collectGarbage() {
  if (global.gc) global.gc();
}

function runWorker(workload, kindName) {
  const measurements = [];
  collectGarbage();
  const rssBefore = process.memoryUsage().rss;
  const store = kindName === 'BeyondHeap' ? new BeyondMap() : new MegaHash();

  const writeStart = performance.now();
  for (let index = 1; index <= size; index++) {
    const key = keyFor(workload, index);
    const value = Buffer.from(valueFor(workload, index));
    if (kindName === 'BeyondHeap') {
      store.set(key, value);
    } else {
      // MegaHash's published benchmark uses Buffer keys and values on writes.
      store.set(Buffer.from(key), value);
    }
  }
  const writeMs = performance.now() - writeStart;
  collectGarbage();
  const rssAfterWrite = process.memoryUsage().rss;

  let checksum = 0;
  const readStart = performance.now();
  for (let index = 1; index <= size; index++) {
    const value = store.get(keyFor(workload, index));
    if (value !== undefined) checksum += value.length;
  }
  const readMs = performance.now() - readStart;
  if (checksum === 0) throw new Error(`${workload} read checksum was empty`);

  let copyReadMs = readMs;
  if (kindName === 'BeyondHeap') {
    checksum = 0;
    const copyReadStart = performance.now();
    for (let index = 1; index <= size; index++) {
      const value = store.getCopy(keyFor(workload, index));
      if (value !== undefined) checksum += value.length;
    }
    copyReadMs = performance.now() - copyReadStart;
    if (checksum === 0) throw new Error(`${workload} copied read checksum was empty`);
  }

  let found = 0;
  const hasStart = performance.now();
  for (let index = 1; index <= size; index++) {
    if (store.has(keyFor(workload, index))) found++;
  }
  const hasMs = performance.now() - hasStart;
  if (found !== size) throw new Error(`${workload} existence check missed keys`);

  const result = {
    insertOpsPerSecond: Math.round(size * 1000 / writeMs),
    lookupOpsPerSecond: Math.round(size * 1000 / readMs),
    copyLookupOpsPerSecond: Math.round(size * 1000 / copyReadMs),
    hasOpsPerSecond: Math.round(size * 1000 / hasMs),
    rssDeltaBytes: rssAfterWrite - rssBefore,
  };
  if (kindName === 'BeyondHeap') store.close();
  else store.clear();
  return result;
}

if (process.argv.includes('--worker')) {
  const workload = process.argv[process.argv.indexOf('--workload') + 1];
  const kindName = process.argv[process.argv.indexOf('--kind') + 1];
  console.log(JSON.stringify(runWorker(workload, kindName)));
  process.exit(0);
}

function benchmark(workload, kindName) {
  const measurements = [];
  for (let run = 0; run < iterations + 1; run++) {
    const args = [
      '--expose-gc',
      __filename,
      '--worker',
      '--workload', workload,
      '--kind', kindName,
      '--size', String(size),
    ];
    const child = spawnSync(process.execPath, args, { encoding: 'utf8' });
    if (child.status !== 0) {
      throw new Error(child.stderr || `worker failed with status ${child.status}`);
    }
    if (run > 0) measurements.push(JSON.parse(child.stdout));
  }
  const median = (field) => {
    const sorted = measurements.map((item) => item[field]).sort((a, b) => a - b);
    return sorted[Math.floor(sorted.length / 2)];
  };
  return {
    insertOpsPerSecond: Math.round(median('insertOpsPerSecond')),
    lookupOpsPerSecond: Math.round(median('lookupOpsPerSecond')),
    copyLookupOpsPerSecond: Math.round(median('copyLookupOpsPerSecond')),
    hasOpsPerSecond: Math.round(median('hasOpsPerSecond')),
    rssDeltaBytes: Math.round(median('rssDeltaBytes')),
  };
}

const results = {};
for (const workload of ['ideal', 'standard']) {
  results[workload] = {
    BeyondHeap: benchmark(workload, 'BeyondHeap'),
    MegaHash: benchmark(workload, 'MegaHash'),
  };
}

console.log(JSON.stringify({
  workloadDefinitions: {
    ideal: 'base-36 keys; one-byte Buffer values',
    standard: 'decimal keys; MegaHash README 96–127-byte value lengths; Buffer values',
    has: 'additional API-level lookup diagnostic; not measured by MegaHash README scripts',
  },
  size,
  measuredIterations: iterations,
  warmupIterations: 1,
  runtime: process.version,
  platform: `${process.platform}-${process.arch}`,
  cpu: os.cpus()[0]?.model,
  megahashVersion: require('megahash/package.json').version,
  rssNote: 'Median RSS increase after insert and GC, measured in isolated child processes; excludes allocations already reserved by the Node process.',
  results,
}, null, 2));
