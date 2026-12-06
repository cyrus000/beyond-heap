/// <reference types="node" />

export type BeyondValue = string | Buffer | Uint8Array;

export interface MemoryUsage {
  /** Estimated native-owned key and value payload bytes (excludes container overhead). */
  payloadBytes: number;
  entries: number;
}

/** Native-memory map prototype. Keys are copied on set; binary get results are zero-copy views. */
export class BeyondMap {
  constructor();
  readonly size: number;
  set(key: string, value: BeyondValue): this;
  /** Store string pairs in one native call; key/value arrays must have equal lengths. */
  setMany(keys: string[], values: string[]): this;
  /**
   * Store fixed-width binary key/value records from packed buffers in one native call.
   * Each key is exactly keyWidth bytes; each value is exactly valueWidth bytes.
   * Stored values are returned as Buffers.
   */
  setManyPacked(keys: Buffer, values: Buffer, keyWidth: number, valueWidth: number): this;
  /**
   * Fill a caller-provided output Buffer with packed lookups. Each result record
   * is a presence byte followed by valueWidth bytes; missing values are zeroed.
   */
  getManyPacked(keys: Buffer, output: Buffer): Buffer;
  /** Fill one byte per packed key with 1 (present) or 0 (missing). */
  hasManyPacked(keys: Buffer, output: Buffer): Buffer;
  get(key: string): string | Buffer | undefined;
  /** Return a copy of binary values; unlike get(), mutations do not affect storage. */
  getCopy(key: string): string | Buffer | undefined;
  /** Read multiple keys in one native call. Missing entries are undefined. */
  getMany(keys: string[]): Array<string | Buffer | undefined>;
  has(key: string): boolean;
  delete(key: string): boolean;
  clear(): void;
  memoryUsage(): MemoryUsage;
  close(): void;
}
