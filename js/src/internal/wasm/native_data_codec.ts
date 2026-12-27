import type {BinDataFactories} from '../data_fast.js';

/** Codec bridge installed after the C++ WASM module has loaded. */
export interface DataCodecBridge {
  validateName(value: string): Uint8Array;
  encode(kind: string, value: Record<string, unknown>): Uint8Array;
  decode(kind: string, bytes: Uint8Array): Record<string, unknown>;
  encodeNative?(kind: string, value: unknown,
    isNodeRef: (v: unknown) => boolean): Uint8Array;
  decodeNative?<T>(kind: string, bytes: Uint8Array,
    factories: BinDataFactories): T;
}

let initialized: DataCodecBridge | null = null;

export function installDataCodecBridge(bridge: DataCodecBridge): void {
  initialized = bridge;
}

export function dataCodecBridge(): DataCodecBridge | null {
  return initialized;
}
