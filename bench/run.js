'use strict';

const os = require('node:os');
const fs = require('node:fs');
const path = require('node:path');
const { performance } = require('node:perf_hooks');
const { createRequire } = require('node:module');
const { BeyondMap } = require('..');
const requireFromHere = createRequire(__filename);

function option(name, fallback) {
  const index = process.argv.indexOf(`--${name}`);
  return index === -1 ? fallback : Number(process.argv[index + 1]);
}

const size = option('size', 100_000);
const iterations = option('iterations', 5);
const valueBytes = option('value-bytes', 16);
const json = process.argv.includes('--json');
if (![size, iterations, valueBytes].every(Number.isSafeInteger) ||
    size < 1 || iterations < 1 || valueBytes < 0) {
  throw new Error('size and iterations must be positive integers; value-bytes must be non-negative');
}

const keys = Array.from({ length: size }, (_, i) => `key:${i}`);
const value = 'v'.repeat(valueBytes);
const packedKeyWidth = 16;
const packedKeys = Buffer.alloc(size * packedKeyWidth);
const packedKeyStrings = new Array(size);
for (let i = 0; i < size; i++) {
  packedKeyStrings[i] = keys[i].padEnd(packedKeyWidth, '\0');
  packedKeys.write(keys[i], i * packedKeyWidth, packedKeyWidth, 'utf8');
}
const packedValues = Buffer.alloc(size * valueBytes, 0x76);
const packedValue = Buffer.alloc(valueBytes, 0x76);
const order = keys.slice();
let seed = 0x12345678;
for (let i = order.length - 1; i > 0; i--) {
  seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
  const j = seed % (i + 1);
  [order[i], order[j]] = [order[j], order[i]];
}

const factories = {
  Map: () => new Map(),
  BeyondMap: () => new BeyondMap(),
};
const skipped = [];
const packageVersions = { 'beyond-heap': require('../package.json').version };
function findPackageVersion(packageName) {
  let directory = path.dirname(requireFromHere.resolve(packageName));
  while (directory !== path.dirname(directory)) {
    const packagePath = path.join(directory, 'package.json');
    try {
      const metadata = JSON.parse(fs.readFileSync(packagePath, 'utf8'));
      if (metadata.name === packageName) return metadata.version;
    } catch {}
    directory = path.dirname(directory);
  }
  return 'unknown';
}
function registerOptional(name, packageName, make) {
  try {
    const loaded = requireFromHere(packageName);
    factories[name] = () => make(loaded);
    packageVersions[packageName] = findPackageVersion(packageName);
  } catch (error) {
    skipped.push({ name, reason: `${packageName} unavailable (${error.code || error.message})` });
  }
}
registerOptional('MegaHash', 'megahash', (loaded) => new loaded());
registerOptional('big-map', 'big-map', (loaded) => new loaded(16, Math.max(1, valueBytes)));
registerOptional('hashmap', 'hashmap', (loaded) => new loaded());
registerOptional('@keyv/bigmap', '@keyv/bigmap', (loaded) => new loaded.BigMap());
registerOptional('@cacheable/memory', '@cacheable/memory', (loaded) =>
  new loaded.CacheableMemory({ useClone: false }));

function makeStore(name) {
  const map = factories[name]();
  const isBeyond = name === 'BeyondMap';
  const supportsHas = typeof map.has === 'function';
  const supportsDelete = typeof map.delete === 'function';
  return {
    raw: map,
    set: (key, val) => map.set(key, val),
    get: (key) => map.get(key),
    has: (key) => supportsHas ? map.has(key) : map.get(key) !== undefined,
    delete: supportsDelete ? (key) => map.delete(key) : null,
    setMany: isBeyond ? (keys, values) => map.setMany(keys, values) : null,
    getMany: isBeyond ? (keys) => map.getMany(keys) : null,
    close: () => { if (isBeyond) map.close(); },
  };
}

function sample(kind, operation) {
  const timings = [];
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    if (operation !== 'insert') {
      for (const key of keys) api.set(key, value);
    }
    const start = performance.now();
    if (operation === 'insert') {
      for (const key of keys) api.set(key, value);
    } else if (operation === 'overwrite') {
      for (const key of order) api.set(key, value);
    } else if (operation === 'lookup') {
      let checksum = 0;
      for (const key of order) checksum += api.get(key)?.length ?? 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    } else if (operation === 'missLookup') {
      let checksum = 0;
      for (const key of order) checksum += api.get(`missing:${key}`)?.length ?? 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    } else if (operation === 'has') {
      let checksum = 0;
      for (const key of order) checksum += api.has(key) ? 1 : 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    } else if (operation === 'missHas') {
      let checksum = 0;
      for (const key of order) checksum += api.has(`missing:${key}`) ? 1 : 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    } else {
      for (const key of order) api.delete(key);
    }
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

function sampleBufferLookup(kind) {
  const timings = [];
  const binaryValue = Buffer.alloc(valueBytes, 0x76);
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    for (const key of keys) api.set(key, binaryValue);
    const start = performance.now();
    let checksum = 0;
    for (const key of order) {
      const result = api.get(key);
      checksum += result?.length ?? 0;
      if (result?.length) checksum += result[0];
    }
    globalThis.__beyondHeapBenchmarkSink = checksum;
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

function sampleBatch(kind, operation) {
  const timings = [];
  const values = new Array(size).fill(value);
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    if (operation === 'lookup') {
      if (api.setMany) api.setMany(keys, values);
      else for (let i = 0; i < size; i++) api.set(keys[i], value);
    }
    const start = performance.now();
    if (operation === 'insert') {
      if (api.setMany) api.setMany(keys, values);
      else for (let i = 0; i < size; i++) api.set(keys[i], values[i]);
    } else if (api.getMany) {
      const result = api.getMany(order);
      let checksum = 0;
      for (let i = 0; i < result.length; i++) checksum += result[i]?.length ?? 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    } else {
      let checksum = 0;
      for (let i = 0; i < size; i++) checksum += api.get(order[i])?.length ?? 0;
      globalThis.__beyondHeapBenchmarkSink = checksum;
    }
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

function samplePackedInsert(kind) {
  const timings = [];
  const keyViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedKeys.subarray(i * packedKeyWidth, (i + 1) * packedKeyWidth))
    : null;
  const valueViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedValues.subarray(i * valueBytes, (i + 1) * valueBytes))
    : null;
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    const start = performance.now();
    if (kind === 'BeyondMap') {
      api.raw.setManyPacked(packedKeys, packedValues, packedKeyWidth, valueBytes);
    } else if (kind === 'MegaHash') {
      for (let i = 0; i < size; i++) api.raw.set(keyViews[i], valueViews[i]);
    } else {
      for (let i = 0; i < size; i++) api.set(packedKeyStrings[i], packedValue);
    }
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

function samplePackedLookup(kind) {
  const timings = [];
  const keyViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedKeys.subarray(i * packedKeyWidth, (i + 1) * packedKeyWidth))
    : null;
  const valueViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedValues.subarray(i * valueBytes, (i + 1) * valueBytes))
    : null;
  const outputWidth = valueBytes + 1;
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    if (kind === 'BeyondMap') {
      api.raw.setManyPacked(packedKeys, packedValues, packedKeyWidth, valueBytes);
    } else if (kind === 'MegaHash') {
      for (let i = 0; i < size; i++) api.raw.set(keyViews[i], valueViews[i]);
    } else {
      for (let i = 0; i < size; i++) api.set(packedKeyStrings[i], packedValue);
    }
    const output = Buffer.alloc(size * outputWidth);
    const start = performance.now();
    if (kind === 'BeyondMap') {
      api.raw.getManyPacked(packedKeys, output);
    } else if (kind === 'MegaHash') {
      for (let i = 0; i < size; i++) {
        const result = api.get(keyViews[i]);
        const offset = i * outputWidth;
        output[offset] = result === undefined ? 0 : 1;
        if (result && valueBytes) result.copy(output, offset + 1, 0, valueBytes);
      }
    } else {
      for (let i = 0; i < size; i++) {
        const result = api.get(packedKeyStrings[i]);
        const offset = i * outputWidth;
        output[offset] = result === undefined ? 0 : 1;
        if (result && valueBytes) {
          if (Buffer.isBuffer(result)) result.copy(output, offset + 1, 0, valueBytes);
          else output.write(result, offset + 1, valueBytes, 'utf8');
        }
      }
    }
    let checksum = 0;
    for (let i = 0; i < size; i++) {
      const offset = i * outputWidth;
      checksum += output[offset];
      if (valueBytes) checksum += output[offset + 1];
    }
    globalThis.__beyondHeapBenchmarkSink = checksum;
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

function samplePackedHas(kind) {
  const timings = [];
  const keyViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedKeys.subarray(i * packedKeyWidth, (i + 1) * packedKeyWidth))
    : null;
  const valueViews = kind === 'MegaHash'
    ? Array.from({ length: size }, (_, i) => packedValues.subarray(i * valueBytes, (i + 1) * valueBytes))
    : null;
  for (let run = 0; run < iterations + 1; run++) {
    const api = makeStore(kind);
    if (kind === 'BeyondMap') {
      api.raw.setManyPacked(packedKeys, packedValues, packedKeyWidth, valueBytes);
    } else if (kind === 'MegaHash') {
      for (let i = 0; i < size; i++) api.raw.set(keyViews[i], valueViews[i]);
    } else {
      for (let i = 0; i < size; i++) api.set(packedKeyStrings[i], packedValue);
    }
    const output = Buffer.alloc(size);
    const start = performance.now();
    if (kind === 'BeyondMap') {
      api.raw.hasManyPacked(packedKeys, output);
    } else if (kind === 'MegaHash') {
      for (let i = 0; i < size; i++) output[i] = api.has(keyViews[i]) ? 1 : 0;
    } else {
      for (let i = 0; i < size; i++) output[i] = api.has(packedKeyStrings[i]) ? 1 : 0;
    }
    let checksum = 0;
    for (const present of output) checksum += present;
    globalThis.__beyondHeapBenchmarkSink = checksum;
    const elapsedMs = performance.now() - start;
    if (run > 0) timings.push(elapsedMs);
    api.close();
  }
  timings.sort((a, b) => a - b);
  const medianMs = timings[Math.floor(timings.length / 2)];
  return { medianMs: Number(medianMs.toFixed(3)), opsPerSecond: Math.round(size * 1000 / medianMs) };
}

const results = {};
for (const kind of Object.keys(factories)) {
  results[kind] = {};
  const operations = kind === 'big-map'
    ? ['insert', 'lookup', 'missLookup']
    : ['insert', 'overwrite', 'lookup', 'missLookup', 'has', 'missHas', 'delete'];
  for (const operation of operations) {
    results[kind][operation] = sample(kind, operation);
  }
  if (kind !== 'big-map') results[kind].bufferLookup = sampleBufferLookup(kind);
  results[kind].batchInsert = sampleBatch(kind, 'insert');
  results[kind].batchLookup = sampleBatch(kind, 'lookup');
  if (kind !== 'big-map') {
    results[kind].packedInsert = samplePackedInsert(kind);
    results[kind].packedLookup = samplePackedLookup(kind);
    results[kind].packedHas = samplePackedHas(kind);
  }
}

const report = {
  benchmark: 'beyond-heap-comparison',
  generatedAt: new Date().toISOString(),
  runtime: { node: process.version, platform: process.platform, arch: process.arch },
  machine: { cpus: os.cpus().length, model: os.cpus()[0]?.model, totalMemoryBytes: os.totalmem() },
  config: { size, iterations, valueBytes },
  packageVersions,
  results,
  skipped,
  note: 'Same string key/value workload. Package features and storage semantics differ; this is a local microbenchmark, not a universal ranking.',
};
if (json) {
  process.stdout.write(`${JSON.stringify(report, null, 2)}\n`);
} else {
  console.log(`BeyondHeap comparison | Node ${process.version} | ${process.platform}/${process.arch}`);
  console.log(`${size.toLocaleString()} entries, ${valueBytes} byte string values; median of ${iterations} runs`);
  console.log('Packages:', Object.entries(packageVersions).map(([name, version]) => `${name}@${version}`).join(', '));
  console.table(Object.entries(results).flatMap(([implementation, metrics]) =>
    Object.entries(metrics).map(([operation, result]) => ({
      implementation, operation, 'ops/sec': result.opsPerSecond, 'median ms': result.medianMs,
    }))));
  console.log('Microbenchmark only; do not infer a universal winner from this workload.');
  if (skipped.length) console.log('Optional packages not installed:', skipped.map(({ name }) => name).join(', '));
}
