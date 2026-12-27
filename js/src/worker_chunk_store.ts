/**
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import type {ChunkStore, Deadline} from './runtime_options.js';
import {type A11Runtime} from './runtime_backend.js';
import {Chunk, ChunkMetadata, NodeFragment, validateName} from './data.js';
import {
  DATA_FACTORIES,
  fastValidFragment,
  fastValidMetadata,
  isNodeRefValue,
  type BinDataFactories,
} from './internal/data_fast.js';
import {invalidArgumentError, isOk, isStatus, statusFromUnknown,
  type NonOkStatus, type Status, type StatusOr} from './status.js';
import {checkedDeadline, failure, fromRaw, toRaw} from './internal/wasm/fragment_bridge.js';
import {statusFromBridgeValue} from './internal/wasm/status_bridge.js';

export interface WorkerStoreHandle {
  get(sequence: number, options?: {deadlineMs?: number}):
    Promise<Record<string, unknown>>;
  getByArrival(order: number, options?: {deadlineMs?: number}):
    Promise<Record<string, unknown>>;
  next(limit?: number, options?: {deadlineMs?: number}):
    Promise<Array<Record<string, unknown> | null>>;
  putMany(fragments: Array<Record<string, unknown>>): Promise<number[]>;
  putManyBin?(fragments: readonly NodeFragment[],
    isNodeRef: (v: unknown) => boolean,
    options?: {deadlineMs?: number}): Promise<number[]> | null;
  putManyBinSync?(fragments: readonly NodeFragment[],
    isNodeRef: (v: unknown) => boolean): number[] | Promise<number[]> | undefined;
  nextBin?(limit: number, factories: BinDataFactories,
    options?: {deadlineMs?: number}): Promise<Array<NodeFragment | null>> | null;
  nextBinSync?(limit: number, factories: BinDataFactories,
    deadlineMsOrOptions?: number | {deadlineMs?: number}):
    Array<NodeFragment | null> | Promise<Array<NodeFragment | null>> | undefined;
  clearData(sequence: number): Promise<Record<string, unknown>>;
  arrivalSequence(order: number): Promise<number>;
  finalSequence(): Promise<number | null>;
  size(): Promise<number>;
  close(status: {code: number; message: string}, options?:
    {returnExisting?: boolean}): Promise<{code: number; message: string}>;
}

const EMPTY_DEADLINE_OPTIONS: {deadlineMs?: number} = Object.freeze({});

function onStoreCursorError(error: unknown): NonOkStatus {
  return failure(error, 'Native store cursor failed.');
}

function onStoreWriteError(error: unknown): NonOkStatus {
  return failure(error, 'Native store write failed.');
}

function deadlineOptions(value: Deadline | undefined):
    StatusOr<{deadlineMs?: number}> {
  if (value === undefined) return EMPTY_DEADLINE_OPTIONS;
  const checked = checkedDeadline(value);
  if (!isOk(checked)) return checked;
  if (checked === null) return EMPTY_DEADLINE_OPTIONS;
  const epoch = checked instanceof Date ? checked.getTime() : checked;
  if (!Number.isSafeInteger(Math.ceil(epoch))) {
    return invalidArgumentError('Deadline is outside the supported epoch range.');
  }
  return {deadlineMs: Math.ceil(epoch)};
}

/** The public LocalChunkStore API over the native C++ ChunkStore instance. */
export class WorkerChunkStore implements ChunkStore {
  private constructor(id: string, private readonly native: WorkerStoreHandle) {
    this.id = id;
  }

  private readonly id: string;

  getId(): StatusOr<string> { return this.id; }

  static create(id: string,
      options?: {runtime: A11Runtime}): StatusOr<WorkerChunkStore> {
    if (options?.runtime === undefined) {
      return invalidArgumentError(
        'LocalChunkStore.create requires an initialized runtime.');
    }
    return options.runtime.createChunkStore(id);
  }

  static fromHandle(id: string, native: WorkerStoreHandle):
      StatusOr<WorkerChunkStore> {
    const status = validateName(id);
    return isOk(status) ? new WorkerChunkStore(id, native) : status;
  }

  async get(sequence: number, deadline?: Deadline):
      Promise<StatusOr<NodeFragment>> {
    const options = deadlineOptions(deadline);
    if (!isOk(options)) return options;
    try { return fromRaw(await this.native.get(sequence, options)); }
    catch (error) { return failure(error, 'Native store read failed.'); }
  }

  async getByArrivalOrder(order: number, deadline?: Deadline):
      Promise<StatusOr<NodeFragment>> {
    const options = deadlineOptions(deadline);
    if (!isOk(options)) return options;
    try { return fromRaw(await this.native.getByArrival(order, options)); }
    catch (error) { return failure(error, 'Native arrival read failed.'); }
  }

  next(deadline?: Deadline, limit = 1):
      Promise<StatusOr<Array<NodeFragment | null>>> {
    let deadlineMs: number | undefined;
    if (deadline !== undefined && deadline !== null) {
      if (typeof deadline === 'number') {
        if (!Number.isFinite(deadline) || !Number.isSafeInteger(Math.ceil(deadline))) {
          const options = deadlineOptions(deadline);
          if (!isOk(options)) return Promise.resolve(options);
          deadlineMs = options.deadlineMs;
        } else {
          deadlineMs = Math.ceil(deadline);
        }
      } else {
        const options = deadlineOptions(deadline);
        if (!isOk(options)) return Promise.resolve(options);
        deadlineMs = options.deadlineMs;
      }
    }
    if (Number.isSafeInteger(limit) && limit > 0 && limit <= 0xffff_ffff) {
      if (this.native.nextBinSync !== undefined) {
        try {
          const fast = this.native.nextBinSync(limit, DATA_FACTORIES, deadlineMs);
          if (fast !== undefined) {
            if (!(fast instanceof Promise)) return Promise.resolve(fast);
            return fast.then(undefined, onStoreCursorError);
          }
        } catch (error) {
          return Promise.resolve(failure(error, 'Native store cursor failed.'));
        }
      }
      if (this.native.nextBin !== undefined) {
        const options = deadlineMs === undefined ? EMPTY_DEADLINE_OPTIONS : {deadlineMs};
        try {
          const fast = this.native.nextBin(limit, DATA_FACTORIES, options);
          if (fast !== null) return fast.then(undefined, onStoreCursorError);
        } catch (error) {
          return Promise.resolve(failure(error, 'Native store cursor failed.'));
        }
      }
    }
    const options = deadlineMs === undefined ? EMPTY_DEADLINE_OPTIONS : {deadlineMs};
    return this.native.next(limit, options).then(raw => {
      const count = raw.length;
      const result = new Array<NodeFragment | null>(count);
      for (let i = 0; i < count; i += 1) {
        const item = raw[i];
        if (item === null || item === undefined) {
          result[i] = null;
        } else {
          const fragment = fromRaw(item);
          if (!isOk(fragment)) return fragment;
          result[i] = fragment;
        }
      }
      return result;
    }, onStoreCursorError);
  }

  async put(fragment: NodeFragment): Promise<StatusOr<number>> {
    const values = await this.putMany([fragment]);
    return isOk(values) ? values[0]! : values;
  }

  putMany(fragments: readonly NodeFragment[]):
      Promise<StatusOr<number[]>> {
    const count = fragments.length;
    const storeId = this.id;
    const hasSync = this.native.putManyBinSync !== undefined;
    if (hasSync || this.native.putManyBin !== undefined) {
      let allFastValid = true;
      let lastValidMeta: ChunkMetadata | null = null;
      for (let i = 0; i < count; i += 1) {
        const fragment = fragments[i]!;
        if (!(fragment instanceof NodeFragment)) {
          allFastValid = false;
          break;
        }
        if (fragment.id !== storeId) {
          return Promise.resolve(
            invalidArgumentError('Fragment belongs to another node.'));
        }
        if (typeof fragment.continued !== 'boolean') {
          allFastValid = false;
          break;
        }
        const seq = fragment.seq;
        if (seq !== null &&
            (typeof seq !== 'number' || !Number.isSafeInteger(seq) ||
              seq < 0 || seq > 0xffff_ffff)) {
          allFastValid = false;
          break;
        }
        const payload = fragment.data;
        if (payload instanceof Chunk) {
          if (typeof payload.ref !== 'string' ||
              !(payload.data instanceof Uint8Array) ||
              (payload.ref.length > 0 && payload.data.byteLength > 0)) {
            allFastValid = false;
            break;
          }
          const meta = payload.metadata;
          if (meta !== null && meta !== lastValidMeta) {
            if (!(meta instanceof ChunkMetadata) || !fastValidMetadata(meta)) {
              allFastValid = false;
              break;
            }
            lastValidMeta = meta;
          }
        } else if (!fastValidFragment(fragment)) {
          allFastValid = false;
          break;
        }
      }
      if (allFastValid) {
        try {
          if (hasSync) {
            const fast = this.native.putManyBinSync!(fragments, isNodeRefValue);
            if (fast !== undefined) {
              if (!(fast instanceof Promise)) return Promise.resolve(fast);
              return fast.then(undefined, onStoreWriteError);
            }
          }
          if (this.native.putManyBin !== undefined) {
            const fast = this.native.putManyBin(fragments, isNodeRefValue);
            if (fast !== null) return fast.then(undefined, onStoreWriteError);
          }
        } catch (error) {
          return Promise.resolve(failure(error, 'Native store write failed.'));
        }
      }
    }
    const raw = new Array<Record<string, unknown>>(count);
    for (let i = 0; i < count; i += 1) {
      const fragment = fragments[i]!;
      const value = toRaw(fragment);
      if (!isOk(value)) return Promise.resolve(value);
      if (value.id !== storeId) {
        return Promise.resolve(
          invalidArgumentError('Fragment belongs to another node.'));
      }
      raw[i] = value;
    }
    return this.native.putMany(raw).then(undefined, onStoreWriteError);
  }

  async clearData(sequence: number): Promise<StatusOr<NodeFragment>> {
    try { return fromRaw(await this.native.clearData(sequence)); }
    catch (error) { return failure(error, 'Native store clear failed.'); }
  }

  async getSeqForArrivalOrder(order: number): Promise<StatusOr<number>> {
    try { return await this.native.arrivalSequence(order); }
    catch (error) { return failure(error, 'Native arrival lookup failed.'); }
  }

  async getFinalSeq(): Promise<StatusOr<number | null>> {
    try { return await this.native.finalSequence(); }
    catch (error) { return failure(error, 'Native final sequence lookup failed.'); }
  }

  async closeWritesWithStatus(status: Status,
      returnStatusIfAlreadyClosed = false): Promise<Status> {
    if (!isStatus(status)) return invalidArgumentError('status must be an A11 Status.');
    try {
      return statusFromBridgeValue(await this.native.close(status,
        {returnExisting: returnStatusIfAlreadyClosed}),
      'Native store close failed.');
    } catch (error) {
      return failure(error, 'Native store close failed.');
    }
  }

  async size(): Promise<StatusOr<number>> {
    try { return await this.native.size(); }
    catch (error) { return statusFromUnknown(error, 'Native store size failed.'); }
  }
}
