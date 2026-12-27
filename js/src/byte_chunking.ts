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

import {type ByteSource} from './bytes.js';
import {toBytesView} from './internal/bytes_view.js';
import {allocOwnedBytes, copyOwnedBytes} from './internal/data_msgpack.js';
import {framingBridge} from './internal/wasm/native_framing.js';
import {
  alreadyExistsError,
  failedPreconditionError,
  invalidArgumentError,
  isOk,
  okStatus,
  outOfRangeError,
  resourceExhaustedError,
  type Status,
  type StatusOr,
} from './status.js';

const COMPLETE_METADATA_SIZE = 9;
const CHUNK_METADATA_SIZE = 13;
const FIRST_CHUNK_METADATA_SIZE = 17;
/** Smallest packet that can carry first-chunk metadata and one payload byte. */
export const MINIMUM_BYTE_PACKET_SIZE = FIRST_CHUNK_METADATA_SIZE + 1;
const UINT32_MAX = 0xffff_ffff;
const UINT64_MAX = 0xffff_ffff_ffff_ffffn;

/** Packet shapes in the Action Engine-compatible byte framing format. */
export enum BytePacketType {
  /** One packet contains the complete logical message. */
  COMPLETE_BYTES = 0x00,
  /** One numbered packet of a known packet count. */
  BYTE_CHUNK = 0x01,
  /** One numbered packet whose final bytes carry the message length. */
  LENGTH_SUFFIXED_BYTE_CHUNK = 0x02,
}

/** Parsed packet metadata plus an owned payload slice. */
export interface BytePacket {
  /** Framing layout used by this packet. */
  type: BytePacketType;
  /** Owned application payload slice. */
  payload: Uint8Array;
  /** Temporary logical-message id. */
  transientId: bigint;
  /** Zero-based packet position. */
  sequence: number;
  /** Total packets, when carried by this layout. */
  packetCount: number;
}

/** Packet and incomplete-message memory bounds for a binary channel. */
export interface ByteChunkingOptions {
  /** Maximum encoded size of each transport packet. */
  packetSize?: number;
  /** Maximum reassembled logical message size. */
  maxMessageSize?: number;
  /** Simultaneous incomplete message ids retained. */
  maxPendingMessages?: number;
  /** Aggregate bytes retained by incomplete messages. */
  maxPendingBytes?: number;
}

/** Validated, default-filled form of {@link ByteChunkingOptions}. */
export interface NormalizedByteChunkingOptions {
  /** Maximum encoded size of each transport packet. */
  packetSize: number;
  /** Maximum reassembled logical message size. */
  maxMessageSize: number;
  /** Simultaneous incomplete message ids retained. */
  maxPendingMessages: number;
  /** Aggregate bytes retained by incomplete messages. */
  maxPendingBytes: number;
}

function writeU32LE(buf: Uint8Array, off: number, v: number): void {
  buf[off] = v & 0xff;
  buf[off + 1] = (v >>> 8) & 0xff;
  buf[off + 2] = (v >>> 16) & 0xff;
  buf[off + 3] = (v >>> 24) & 0xff;
}

function writeU64LE(buf: Uint8Array, off: number, idLo: number, idHi: number): void {
  writeU32LE(buf, off, idLo);
  writeU32LE(buf, off + 4, idHi);
}

function readU32LE(buf: Uint8Array, off: number): number {
  return (buf[off]! | (buf[off + 1]! << 8) |
    (buf[off + 2]! << 16) | (buf[off + 3]! << 24)) >>> 0;
}

function readU64LE(buf: Uint8Array, off: number): bigint {
  const lo = readU32LE(buf, off);
  const hi = readU32LE(buf, off + 4);
  return hi === 0 ? BigInt(lo) : (BigInt(hi) << 32n) | BigInt(lo);
}

/** Validate packet/memory relationships and apply channel defaults. */
export function normalizeByteChunkingOptions(
  options: ByteChunkingOptions = {},
): StatusOr<NormalizedByteChunkingOptions> {
  try {
    if (typeof options !== 'object' || options === null) {
      return invalidArgumentError('Byte chunking options must be an object.');
    }
    const result: NormalizedByteChunkingOptions = {
      packetSize: options.packetSize ?? 64 * 1024,
      maxMessageSize: options.maxMessageSize ?? 32 * 1024 * 1024,
      maxPendingMessages: options.maxPendingMessages ?? 64,
      maxPendingBytes: options.maxPendingBytes ?? 64 * 1024 * 1024,
    };
    if (!Number.isSafeInteger(result.packetSize) || result.packetSize < 0) {
      return invalidArgumentError('packetSize must be a nonnegative safe integer.');
    }
    if (!Number.isSafeInteger(result.maxMessageSize) || result.maxMessageSize < 0) {
      return invalidArgumentError('maxMessageSize must be a nonnegative safe integer.');
    }
    if (!Number.isSafeInteger(result.maxPendingMessages) || result.maxPendingMessages < 0) {
      return invalidArgumentError('maxPendingMessages must be a nonnegative safe integer.');
    }
    if (!Number.isSafeInteger(result.maxPendingBytes) || result.maxPendingBytes < 0) {
      return invalidArgumentError('maxPendingBytes must be a nonnegative safe integer.');
    }
    if (framingBridge() === null) return failedPreconditionError(
      'Initialize A11 WASM before validating byte chunking options.');
    if (result.packetSize < MINIMUM_BYTE_PACKET_SIZE) {
      return invalidArgumentError(
        `byte packet_size must be at least ${MINIMUM_BYTE_PACKET_SIZE}`,
      );
    }
    if (
      result.maxMessageSize === 0 ||
      result.maxPendingMessages === 0 ||
      result.maxPendingBytes === 0
    ) {
      return invalidArgumentError('byte chunking limits must all be positive');
    }
    if (result.packetSize > result.maxMessageSize + COMPLETE_METADATA_SIZE) {
      return invalidArgumentError(
        'byte packet_size must not exceed max_message_size plus metadata',
      );
    }
    return result;
  } catch (error) {
    return invalidArgumentError('Byte chunking options could not be read.', [], error);
  }
}

function normalizeTransientId(value: bigint | number): StatusOr<bigint> {
  if (typeof value === 'bigint') {
    return value >= 0n && value <= UINT64_MAX
      ? value
      : outOfRangeError('transientId must be an unsigned 64-bit integer.');
  }
  if (!Number.isSafeInteger(value) || value < 0) {
    return invalidArgumentError(
      'transientId must be a non-negative safe integer or bigint.',
    );
  }
  return BigInt(value);
}

/** Split bytes using Action Engine's fixed little-endian packet suffixes. */
export function splitBytesIntoPackets(
  source: ByteSource,
  transientId: bigint | number,
  packetSize = 64 * 1024,
): StatusOr<Uint8Array[]> {
  const bytes = source instanceof Uint8Array ? source : toBytesView(source);
  if (!isOk(bytes)) return bytes;
  const id = normalizeTransientId(transientId);
  if (!isOk(id)) return id;
  if (!Number.isSafeInteger(packetSize) || packetSize < 0) {
    return invalidArgumentError(
      'packetSize must be a nonnegative safe integer.',
    );
  }
  if (framingBridge() === null) return failedPreconditionError(
    'Initialize A11 WASM before using A11 protocol codecs.');
  if (packetSize < MINIMUM_BYTE_PACKET_SIZE) {
    return invalidArgumentError(
      `byte packet_size must be at least ${MINIMUM_BYTE_PACKET_SIZE}`,
    );
  }
  const idLo = id <= 0xffff_ffffn ? Number(id) : Number(id & 0xffff_ffffn);
  const idHi = id <= 0xffff_ffffn ? 0 : Number(id >> 32n);
  const totalLen = bytes.byteLength;
  if (totalLen <= packetSize - COMPLETE_METADATA_SIZE) {
    const out = allocOwnedBytes(totalLen + COMPLETE_METADATA_SIZE);
    if (totalLen > 0) out.set(bytes, 0);
    writeU64LE(out, totalLen, idLo, idHi);
    out[totalLen + 8] = BytePacketType.COMPLETE_BYTES;
    return [out];
  }
  const firstPayloadSize = packetSize - FIRST_CHUNK_METADATA_SIZE;
  const laterPayloadSize = packetSize - CHUNK_METADATA_SIZE;
  const remaining = totalLen - firstPayloadSize;
  const laterCount = Math.ceil(remaining / laterPayloadSize);
  if (laterCount >= UINT32_MAX) {
    return outOfRangeError('byte message requires too many packets');
  }
  const packetCount = laterCount + 1;
  const slabLen = totalLen + FIRST_CHUNK_METADATA_SIZE +
    laterCount * CHUNK_METADATA_SIZE;
  const slab = allocOwnedBytes(slabLen);
  const packets = new Array<Uint8Array>(packetCount);

  let srcOff = 0;
  let dstOff = 0;
  // First packet: [payload][packetCount][seq=0][transientId][0x02]
  slab.set(bytes.subarray(0, firstPayloadSize), 0);
  writeU32LE(slab, firstPayloadSize, packetCount);
  writeU32LE(slab, firstPayloadSize + 4, 0);
  writeU64LE(slab, firstPayloadSize + 8, idLo, idHi);
  slab[firstPayloadSize + 16] = BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK;
  const firstLen = firstPayloadSize + FIRST_CHUNK_METADATA_SIZE;
  packets[0] = slab.subarray(0, firstLen);
  srcOff = firstPayloadSize;
  dstOff = firstLen;

  for (let seq = 1; seq < packetCount; seq += 1) {
    const payloadSize = Math.min(laterPayloadSize, totalLen - srcOff);
    slab.set(bytes.subarray(srcOff, srcOff + payloadSize), dstOff);
    const metaOff = dstOff + payloadSize;
    writeU32LE(slab, metaOff, seq);
    writeU64LE(slab, metaOff + 4, idLo, idHi);
    slab[metaOff + 12] = BytePacketType.BYTE_CHUNK;
    const pktLen = payloadSize + CHUNK_METADATA_SIZE;
    packets[seq] = slab.subarray(dstOff, dstOff + pktLen);
    srcOff += payloadSize;
    dstOff += pktLen;
  }
  return packets;
}

/** Parse one Action Engine byte packet without retaining its input buffer. */
export function parseBytePacket(source: ByteSource): StatusOr<BytePacket> {
  const packet = source instanceof Uint8Array ? source : toBytesView(source);
  if (!isOk(packet)) return packet;
  if (framingBridge() === null) return failedPreconditionError(
    'Initialize A11 WASM before using A11 protocol codecs.');
  const len = packet.byteLength;
  if (len < COMPLETE_METADATA_SIZE) {
    return invalidArgumentError(
      'byte packet is shorter than complete-packet metadata',
    );
  }
  const type = packet[len - 1]!;
  let metadataSize: number;
  if (type === BytePacketType.COMPLETE_BYTES) {
    metadataSize = COMPLETE_METADATA_SIZE;
  } else if (type === BytePacketType.BYTE_CHUNK) {
    metadataSize = CHUNK_METADATA_SIZE;
  } else if (type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK) {
    metadataSize = FIRST_CHUNK_METADATA_SIZE;
  } else {
    return invalidArgumentError('byte packet has an unknown type');
  }
  if (len < metadataSize) {
    return invalidArgumentError(
      'byte packet is shorter than its declared metadata',
    );
  }
  const transientOffset = len - COMPLETE_METADATA_SIZE;
  const transientId = readU64LE(packet, transientOffset);
  let sequence = 0;
  let packetCount = 0;
  if (type !== BytePacketType.COMPLETE_BYTES) {
    const seqOffset = transientOffset - 4;
    sequence = readU32LE(packet, seqOffset);
    if (type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK) {
      packetCount = readU32LE(packet, seqOffset - 4);
      if (sequence !== 0 || packetCount === 0) {
        return invalidArgumentError(
          'first byte chunk must have sequence zero and a positive count',
        );
      }
    }
  }
  return {
    type: type as BytePacketType,
    transientId,
    sequence,
    packetCount,
    payload: copyOwnedBytes(packet, 0, len - metadataSize),
  };
}

interface PendingMessage {
  packetCount: number | null;
  chunks: Map<number, Uint8Array> | null;
  // Single contiguous buffer for in-order streams (0, 1, 2, ...).
  contig: Uint8Array | null;
  contigOffsets: number[] | null;
  firstPayloadLen: number;
  laterPayloadLen: number;
  receivedCount: number;
  byteCount: number;
}

/** Bounded native byte-message reassembly. */
export class ByteReassembler {
  readonly options: Readonly<NormalizedByteChunkingOptions>;
  private readonly pending = new Map<number | bigint, PendingMessage>();
  private pendingBytes = 0;
  private disposed = false;

  private constructor(options: NormalizedByteChunkingOptions) {
    this.options = Object.freeze({...options});
  }

  static create(options: ByteChunkingOptions = {}): StatusOr<ByteReassembler> {
    const normalized = normalizeByteChunkingOptions(options);
    if (!isOk(normalized)) return normalized;
    if (framingBridge() === null) return failedPreconditionError(
      'Initialize A11 WASM before creating a byte reassembler.');
    return new ByteReassembler(normalized);
  }

  private assertLive(): void {
    if (this.disposed) throw new Error('reassembler is disposed');
  }

  get pendingMessageCount(): number {
    this.assertLive();
    return this.pending.size;
  }

  get pendingByteCount(): number {
    this.assertLive();
    return this.pendingBytes;
  }

  clear(): Status {
    try {
      this.assertLive();
      this.pending.clear();
      this.pendingBytes = 0;
      return okStatus();
    } catch (error) {
      return failedPreconditionError(
        error instanceof Error ? error.message : 'Byte reassembly clear failed.',
      );
    }
  }

  dispose(): void {
    this.pending.clear();
    this.pendingBytes = 0;
    this.disposed = true;
  }

  private discard(transientKey: number | bigint): void {
    const found = this.pending.get(transientKey);
    if (found !== undefined) {
      this.pendingBytes -= found.byteCount;
      this.pending.delete(transientKey);
    }
  }

  feed(source: ByteSource): StatusOr<Uint8Array | null> {
    const serialized = source instanceof Uint8Array ? source : toBytesView(source);
    if (!isOk(serialized)) return serialized;
    if (this.disposed) {
      return failedPreconditionError('reassembler is disposed');
    }
    const opts = this.options;
    const len = serialized.byteLength;
    if (len > opts.packetSize) {
      return outOfRangeError('incoming byte packet exceeds packet_size');
    }
    if (len < COMPLETE_METADATA_SIZE) {
      return invalidArgumentError(
        'byte packet is shorter than complete-packet metadata',
      );
    }
    const type = serialized[len - 1]!;
    let metadataSize: number;
    if (type === BytePacketType.COMPLETE_BYTES) {
      metadataSize = COMPLETE_METADATA_SIZE;
    } else if (type === BytePacketType.BYTE_CHUNK) {
      metadataSize = CHUNK_METADATA_SIZE;
    } else if (type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK) {
      metadataSize = FIRST_CHUNK_METADATA_SIZE;
    } else {
      return invalidArgumentError('byte packet has an unknown type');
    }
    if (len < metadataSize) {
      return invalidArgumentError(
        'byte packet is shorter than its declared metadata',
      );
    }
    const transientOffset = len - COMPLETE_METADATA_SIZE;
    const idLo = readU32LE(serialized, transientOffset);
    const idHi = readU32LE(serialized, transientOffset + 4);
    const id: number | bigint = idHi === 0
      ? idLo
      : (BigInt(idHi) << 32n) | BigInt(idLo);
    let sequence = 0;
    let packetCount = 0;
    if (type !== BytePacketType.COMPLETE_BYTES) {
      const seqOffset = transientOffset - 4;
      sequence = readU32LE(serialized, seqOffset);
      if (type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK) {
        packetCount = readU32LE(serialized, seqOffset - 4);
        if (sequence !== 0 || packetCount === 0) {
          return invalidArgumentError(
            'first byte chunk must have sequence zero and a positive count',
          );
        }
      }
    }
    const payloadLen = len - metadataSize;
    if (payloadLen > opts.maxMessageSize) {
      this.discard(id);
      return outOfRangeError('incoming byte message exceeds its limit');
    }

    if (type === BytePacketType.COMPLETE_BYTES) {
      if (this.pending.has(id)) {
        this.discard(id);
        return alreadyExistsError(
          'complete byte packet collides with pending chunks',
        );
      }
      return copyOwnedBytes(serialized, 0, payloadLen);
    }

    if (payloadLen === 0) {
      this.discard(id);
      return invalidArgumentError('byte chunk has no payload');
    }
    if (sequence >= opts.maxMessageSize) {
      this.discard(id);
      return outOfRangeError(
        'byte chunk sequence exceeds the configured message bound',
      );
    }
    if (
      type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK &&
      packetCount > opts.maxMessageSize
    ) {
      this.discard(id);
      return outOfRangeError(
        'byte message declares an unreasonable packet count',
      );
    }
    if (
      this.pendingBytes > opts.maxPendingBytes ||
      payloadLen > opts.maxPendingBytes - this.pendingBytes
    ) {
      this.discard(id);
      return resourceExhaustedError(
        'pending byte chunks exceed max_pending_bytes',
      );
    }

    let entry = this.pending.get(id);
    if (entry === undefined) {
      if (this.pending.size >= opts.maxPendingMessages) {
        return resourceExhaustedError(
          'too many byte messages are pending reassembly',
        );
      }
      // Fast path for in-order streams starting at packet 0: copy straight
      // into one pre-sized buffer without per-packet slices or a second copy.
      let contig: Uint8Array | null = null;
      if (
        type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK &&
        packetCount > 1
      ) {
        const estMax = payloadLen +
          (packetCount - 1) * (opts.packetSize - CHUNK_METADATA_SIZE);
        if (estMax <= opts.maxMessageSize && estMax <= 512 * 1024) {
          contig = allocOwnedBytes(estMax);
        }
      }
      entry = {
        packetCount: null,
        chunks: contig !== null ? null : new Map<number, Uint8Array>(),
        contig,
        contigOffsets: null,
        firstPayloadLen: payloadLen,
        laterPayloadLen: -1,
        receivedCount: 0,
        byteCount: 0,
      };
      this.pending.set(id, entry);
    }

    if (type === BytePacketType.LENGTH_SUFFIXED_BYTE_CHUNK) {
      if (entry.packetCount !== null && entry.packetCount !== packetCount) {
        this.discard(id);
        return invalidArgumentError('byte message has conflicting packet counts');
      }
      if (entry.chunks !== null) {
        for (const seq of entry.chunks.keys()) {
          if (seq >= packetCount) {
            this.discard(id);
            return outOfRangeError(
              'byte chunk sequence exceeds the declared packet count',
            );
          }
        }
      }
      entry.packetCount = packetCount;
    }
    if (entry.packetCount !== null && sequence >= entry.packetCount) {
      this.discard(id);
      return outOfRangeError(
        'byte chunk sequence exceeds the declared packet count',
      );
    }

    if (entry.contig !== null) {
      if (sequence < entry.receivedCount) {
        this.discard(id);
        return alreadyExistsError('duplicate byte chunk sequence');
      }
      if (
        entry.byteCount > opts.maxMessageSize ||
        payloadLen > opts.maxMessageSize - entry.byteCount
      ) {
        this.discard(id);
        return outOfRangeError('reassembled byte message exceeds max_message_size');
      }
      if (
        sequence === entry.receivedCount &&
        entry.byteCount + payloadLen <= entry.contig.byteLength
      ) {
        entry.contig.set(serialized.subarray(0, payloadLen), entry.byteCount);
        entry.byteCount += payloadLen;
        this.pendingBytes += payloadLen;
        entry.receivedCount += 1;
        if (entry.contigOffsets !== null) {
          entry.contigOffsets.push(entry.byteCount);
        } else if (sequence === 1) {
          entry.laterPayloadLen = payloadLen;
        } else if (
          sequence > 1 &&
          entry.receivedCount !== entry.packetCount &&
          payloadLen !== entry.laterPayloadLen
        ) {
          const offsets: number[] = [0, entry.firstPayloadLen];
          let pos = entry.firstPayloadLen;
          for (let s = 1; s < sequence; s += 1) {
            pos += entry.laterPayloadLen;
            offsets.push(pos);
          }
          offsets.push(entry.byteCount);
          entry.contigOffsets = offsets;
        }
        if (entry.receivedCount === entry.packetCount) {
          const out = entry.byteCount === entry.contig.byteLength
            ? entry.contig
            : entry.contig.subarray(0, entry.byteCount);
          this.pendingBytes -= entry.byteCount;
          this.pending.delete(id);
          return out;
        }
        return null;
      }
      // Out-of-order arrival: demote contiguous prefix into chunk map.
      const map = new Map<number, Uint8Array>();
      if (entry.contigOffsets !== null) {
        const offsets = entry.contigOffsets;
        for (let s = 0; s < entry.receivedCount; s += 1) {
          map.set(s, entry.contig.subarray(offsets[s]!, offsets[s + 1]!));
        }
      } else if (entry.receivedCount > 0) {
        map.set(0, entry.contig.subarray(0, entry.firstPayloadLen));
        let pos = entry.firstPayloadLen;
        for (let s = 1; s < entry.receivedCount; s += 1) {
          const next = pos + entry.laterPayloadLen;
          map.set(s, entry.contig.subarray(pos, next));
          pos = next;
        }
      }
      entry.chunks = map;
      entry.contig = null;
      entry.contigOffsets = null;
    }

    if (entry.chunks!.has(sequence)) {
      this.discard(id);
      return alreadyExistsError('duplicate byte chunk sequence');
    }
    if (
      entry.byteCount > opts.maxMessageSize ||
      payloadLen > opts.maxMessageSize - entry.byteCount
    ) {
      this.discard(id);
      return outOfRangeError('reassembled byte message exceeds max_message_size');
    }

    const payload = copyOwnedBytes(serialized, 0, payloadLen);
    entry.byteCount += payloadLen;
    this.pendingBytes += payloadLen;
    entry.receivedCount += 1;
    entry.chunks!.set(sequence, payload);

    if (entry.packetCount === null || entry.receivedCount !== entry.packetCount) {
      return null;
    }

    const message = allocOwnedBytes(entry.byteCount);
    let offset = 0;
    const map = entry.chunks!;
    for (let seq = 0; seq < entry.packetCount; seq += 1) {
      const chunk = map.get(seq);
      if (chunk === undefined) return null;
      message.set(chunk, offset);
      offset += chunk.byteLength;
    }
    this.pendingBytes -= entry.byteCount;
    this.pending.delete(id);
    return message;
  }
}
