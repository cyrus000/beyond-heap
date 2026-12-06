'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const { BeyondMap } = require('../');

test('supports string keys and string/binary values', () => {
  const map = new BeyondMap();
  const input = Buffer.from([0, 1, 255]);
  map.set('text', 'hello').set('unicode-value', '雪🙂').set('bytes', input);
  input[0] = 99;
  assert.equal(map.size, 3);
  assert.equal(map.get('text'), 'hello');
  assert.equal(map.get('unicode-value'), '雪🙂');
  assert.deepEqual(map.get('bytes'), Buffer.from([0, 1, 255]));
  map.set('typed-array', new Uint8Array([7, 8]));
  assert.deepEqual(map.get('typed-array'), Buffer.from([7, 8]));
  assert.equal(map.size, 4);
  const oldView = map.get('bytes');
  oldView[1] = 88;
  assert.deepEqual(map.get('bytes'), Buffer.from([0, 88, 255]));
  map.set('bytes', Buffer.from([4, 5]));
  assert.deepEqual(oldView, Buffer.from([0, 88, 255]));
  assert.deepEqual(map.get('bytes'), Buffer.from([4, 5]));
  assert.equal(map.has('text'), true);
  assert.equal(map.has('missing'), false);
  map.close();
});

test('reads UTF-8 and long keys without changing key semantics', () => {
  const map = new BeyondMap();
  const keys = [
    'π/🌎/雪',
    'x'.repeat(512),
    'y'.repeat(70_000),
    'nul\u0000inside',
    'abcdefgh',
    'abcdefghi',
    'zzzzzzzzz',
    '000000000',
  ];
  for (const [index, key] of keys.entries()) map.set(key, `value-${index}`);
  for (const [index, key] of keys.entries()) {
    assert.equal(map.get(key), `value-${index}`);
    assert.equal(map.has(key), true);
  }
  assert.deepEqual(map.getMany(keys), keys.map((_, index) => `value-${index}`));
  for (const key of keys) assert.equal(map.delete(key), true);
  assert.equal(map.size, 0);
  map.set('é/fallback-clear', 'before clear');
  map.clear();
  map.set('é/fallback-clear', 'after clear');
  assert.equal(map.get('é/fallback-clear'), 'after clear');
  map.close();
});

test('preserves distinct JavaScript strings containing lone surrogates', () => {
  const map = new BeyondMap();
  const keys = ['\ud800', '\ud801', '\ufffd', 'prefix\udc00suffix'];
  const values = ['\udfff', '\ufffd', '\ud800\udc00', 'value\ud800'];
  for (const [index, key] of keys.entries()) map.set(key, values[index]);

  assert.equal(map.size, keys.length);
  for (const [index, key] of keys.entries()) {
    assert.equal(map.get(key), values[index]);
    assert.equal(map.has(key), true);
  }
  assert.deepEqual(map.getMany(keys), values);
  assert.equal(map.delete(keys[0]), true);
  assert.equal(map.has(keys[0]), false);
  map.close();
});

test('returned strings survive replacement, deletion, and close', () => {
  const map = new BeyondMap();
  map.set('key', 'native-backed string');
  const previous = map.get('key');
  map.set('key', 'replacement');
  map.delete('key');
  map.close();
  assert.equal(previous, 'native-backed string');
});

test('getCopy returns independent binary buffers', () => {
  const map = new BeyondMap();
  map.set('bytes', Buffer.from([1, 2, 3]));
  const copy = map.getCopy('bytes');
  copy[0] = 99;
  assert.deepEqual(copy, Buffer.from([99, 2, 3]));
  assert.deepEqual(map.get('bytes'), Buffer.from([1, 2, 3]));
  assert.equal(map.getCopy('missing'), undefined);
  map.set('text', 'hello');
  assert.equal(map.getCopy('text'), 'hello');
  map.close();
});

test('zero-copy views remain valid after update, deletion, and close', () => {
  const map = new BeyondMap();
  map.set('bytes', Buffer.from([4, 5, 6]));
  const view = map.get('bytes');
  map.set('bytes', Buffer.from([7, 8]));
  assert.deepEqual(view, Buffer.from([4, 5, 6]));
  map.delete('bytes');
  map.close();
  assert.deepEqual(view, Buffer.from([4, 5, 6]));
});

test('binary value length boundaries retain zero-copy views', () => {
  const map = new BeyondMap();
  const views = [];
  for (const length of [0, 1, 96, 127, 128, 254, 255, 1024]) {
    const value = Buffer.alloc(length, length & 0xff);
    map.set(`length-${length}`, value);
    views.push([length, map.get(`length-${length}`)]);
    assert.deepEqual(map.getCopy(`length-${length}`), value);
  }
  const large = Buffer.alloc(0x00ffffff, 0x5a);
  map.set('large-fallback', large);
  const largeView = map.get('large-fallback');
  map.set('tiny-lifetime', Buffer.from([0x6d]));
  const tinyView = map.get('tiny-lifetime');
  map.set('tiny-lifetime', Buffer.from([0x7e]));
  assert.equal(map.delete('tiny-lifetime'), true);
  map.clear();
  map.close();
  assert.equal(largeView.length, large.length);
  assert.equal(largeView[0], 0x5a);
  assert.equal(largeView.at(-1), 0x5a);
  assert.deepEqual(tinyView, Buffer.from([0x6d]));
  for (const [length, view] of views) {
    assert.equal(view.length, length);
    assert.deepEqual(view, Buffer.alloc(length, length & 0xff));
  }
});

test('reuses arena pages after deleting their last values', () => {
  const map = new BeyondMap();
  const count = 2_000;
  const value = Buffer.alloc(127, 0x5a);
  for (let i = 0; i < count; i++) map.set(`arena-${i}`, value);
  for (let i = 0; i < count; i++) assert.equal(map.delete(`arena-${i}`), true);
  assert.equal(map.size, 0);
  for (let i = 0; i < count; i++) map.set(`reused-${i}`, value);
  for (let i = 0; i < count; i++) {
    assert.deepEqual(map.get(`reused-${i}`), value);
  }
  map.close();
});

test('updates, deletes, clears, and reports payload bytes', () => {
  const map = new BeyondMap();
  map.set('a', 'first');
  map.set('a', 'xy');
  map.set('bc', Buffer.from([1, 2, 3]));
  assert.deepEqual(map.memoryUsage(), { payloadBytes: 8, entries: 2 });
  assert.equal(map.delete('a'), true);
  assert.equal(map.delete('a'), false);
  map.clear();
  assert.equal(map.size, 0);
  map.close();
});

test('supports batched string inserts and reads', () => {
  const map = new BeyondMap();
  map.setMany(['a', 'b'], ['one', 'two']);
  assert.deepEqual(map.getMany(['b', 'missing', 'a']), ['two', undefined, 'one']);
  assert.throws(() => map.setMany(['x'], []), /equal lengths/);
  assert.throws(() => map.setMany(['x', 1], ['y', 'z']), /only string/);
  assert.deepEqual(map.getMany([]), []);
  map.close();
});

test('ingests fixed-width packed records as binary keys and values', () => {
  const map = new BeyondMap();
  map.setManyPacked(
    Buffer.from('a\0b\0'),
    Buffer.from([1, 2, 3, 4]),
    2,
    2,
  );
  assert.deepEqual(map.get('a\0'), Buffer.from([1, 2]));
  assert.deepEqual(map.get('b\0'), Buffer.from([3, 4]));
  map.setManyPacked(Buffer.from('a\0'), Buffer.from([8, 9]), 2, 2);
  assert.deepEqual(map.get('a\0'), Buffer.from([8, 9]));
  const packedResult = Buffer.alloc(9);
  map.getManyPacked(Buffer.from('b\0a\0x\0'), packedResult);
  assert.deepEqual(packedResult, Buffer.from([1, 3, 4, 1, 8, 9, 0, 0, 0]));
  const presence = Buffer.alloc(3);
  map.hasManyPacked(Buffer.from('b\0a\0x\0'), presence);
  assert.deepEqual(presence, Buffer.from([1, 1, 0]));
  assert.throws(() => map.getManyPacked(Buffer.from('a'), Buffer.alloc(0)),
    /divisible by key width/);
  assert.throws(() => map.set('c', 'mixed mode'), /packed-mode/);
  assert.equal(map.delete('a\0'), true);
  assert.deepEqual(map.get('b\0'), Buffer.from([3, 4]));
  map.clear();
  assert.equal(map.size, 0);
  map.setManyPacked(Buffer.from('c\0'), Buffer.from([5, 6]), 2, 2);
  assert.deepEqual(map.get('c\0'), Buffer.from([5, 6]));
  assert.throws(() => map.setManyPacked(Buffer.from('x'), Buffer.alloc(0), 2, 0),
    /divisible by key width/);
  assert.throws(() => map.setManyPacked(Buffer.from('x\0'), Buffer.alloc(0), 2, 1),
    /does not match entry count/);
  map.close();
});

test('packed mode grows, deletes with compaction, and retrieves after rehash', () => {
  const count = 2000;
  const width = 8;
  const keyBytes = Buffer.alloc(count * width);
  const valueBytes = Buffer.alloc(count * width);
  for (let i = 0; i < count; i++) {
    keyBytes.write(`k${String(i).padStart(6, '0')}`, i * width, width, 'ascii');
    valueBytes.writeBigUInt64LE(BigInt(i), i * width);
  }
  const map = new BeyondMap();
  const initial = 500 * width;
  map.setManyPacked(keyBytes.subarray(0, initial), valueBytes.subarray(0, initial), width, width);
  map.setManyPacked(keyBytes.subarray(initial), valueBytes.subarray(initial), width, width);
  assert.equal(map.size, count);
  for (let i = 0; i < count; i += 2) {
    const key = `k${String(i).padStart(6, '0')}\0`;
    assert.equal(map.delete(key), true);
  }
  assert.equal(map.size, count / 2);
  for (let i = 1; i < count; i += 2) {
    const key = `k${String(i).padStart(6, '0')}\0`;
    assert.equal(map.get(key).readBigUInt64LE(), BigInt(i));
  }
  map.close();
});

test('matches Map through growth, overwrite, and cluster deletions', () => {
  const actual = new BeyondMap();
  const expected = new Map();
  let state = 0x5eed;
  for (let i = 0; i < 5000; i++) {
    state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
    const key = `key:${state % 701}`;
    if (state & 1) {
      const value = `value:${state}`;
      actual.set(key, value);
      expected.set(key, value);
    } else {
      assert.equal(actual.delete(key), expected.delete(key));
    }
    assert.equal(actual.size, expected.size);
  }
  for (const [key, value] of expected) assert.equal(actual.get(key), value);
  actual.close();
});

test('rejects invalid inputs and use after close', () => {
  const map = new BeyondMap();
  assert.throws(() => map.set(1, 'x'), /string key/);
  assert.throws(() => map.set('x', {}), /value must be/);
  assert.throws(() => map.set('x', 'y', 'extra'), /string key/);
  assert.throws(() => map.get('x', 'extra'), /string key/);
  map.close();
  assert.throws(() => map.has('x'), /closed/);
});
