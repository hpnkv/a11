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

/* eslint-disable no-redeclare -- TypeScript overload signatures. */

/**
 * Portable outcome codes used across actions, stores, transports, and HTTP.
 *
 * A11 returns these structured outcomes from expected operational failures so
 * an agent can preserve the same meaning across process and language
 * boundaries. Reserve thrown JavaScript errors for code that explicitly opts
 * into the exception helpers below.
 */
export enum StatusCode {
  /** The operation completed successfully. */
  OK = 0,
  /** The caller or owning task cancelled the operation. */
  CANCELLED = 1,
  /** No more specific failure code is known. */
  UNKNOWN = 2,
  /** Input is invalid regardless of current runtime state. */
  INVALID_ARGUMENT = 3,
  /** The operation did not finish before its deadline. */
  DEADLINE_EXCEEDED = 4,
  /** The requested entity does not exist. */
  NOT_FOUND = 5,
  /** The entity being created already exists. */
  ALREADY_EXISTS = 6,
  /** The authenticated caller lacks permission. */
  PERMISSION_DENIED = 7,
  /** A bounded queue, quota, or other resource is exhausted. */
  RESOURCE_EXHAUSTED = 8,
  /** Runtime state must change before this operation is valid. */
  FAILED_PRECONDITION = 9,
  /** The operation was aborted, commonly due to a conflict. */
  ABORTED = 10,
  /** A requested offset or value lies outside its valid range. */
  OUT_OF_RANGE = 11,
  /** This endpoint does not implement the requested operation. */
  UNIMPLEMENTED = 12,
  /** An A11 invariant or implementation failed. */
  INTERNAL = 13,
  /** A transient service or transport is unavailable. */
  UNAVAILABLE = 14,
  /** Data was corrupted or irrecoverably lost. */
  DATA_LOSS = 15,
  /** The caller's identity could not be established. */
  UNAUTHENTICATED = 16,
}

const kDefaultStatusMessages = {
  [StatusCode.OK]: "OK",
  [StatusCode.CANCELLED]: "Cancelled",
  [StatusCode.UNKNOWN]: "Unknown",
  [StatusCode.INVALID_ARGUMENT]: "Invalid Argument",
  [StatusCode.DEADLINE_EXCEEDED]: "Deadline Exceeded",
  [StatusCode.NOT_FOUND]: "Not Found",
  [StatusCode.ALREADY_EXISTS]: "Already Exists",
  [StatusCode.PERMISSION_DENIED]: "Permission Denied",
  [StatusCode.RESOURCE_EXHAUSTED]: "Resource Exhausted",
  [StatusCode.FAILED_PRECONDITION]: "Failed Precondition",
  [StatusCode.ABORTED]: "Aborted",
  [StatusCode.OUT_OF_RANGE]: "Out of Range",
  [StatusCode.UNIMPLEMENTED]: "Unimplemented",
  [StatusCode.INTERNAL]: "Internal",
  [StatusCode.UNAVAILABLE]: "Unavailable",
  [StatusCode.DATA_LOSS]: "Data Loss",
  [StatusCode.UNAUTHENTICATED]: "Unauthenticated",
};

/** Policy applied by {@link getValue} when given a non-OK status. */
export enum InvalidStatusAccessBehaviour {
  /** Abort the Node process when possible. */
  TERMINATE = "TERMINATE",
  /** Throw the code-specific {@link StatusException}. */
  THROW = "THROW",
}

let _invalidStatusAccessBehaviour: InvalidStatusAccessBehaviour =
  InvalidStatusAccessBehaviour.TERMINATE;

interface StatusBase {
  /** Machine-readable portable outcome. */
  code: StatusCode;
  /** Concise description suitable for logs and user-facing diagnostics. */
  message: string;
  /** Structured, serializable application or validation context. */
  details?: object[];

  /** Local exception/diagnostic cause; omitted at serialized boundaries. */
  cause?: unknown;
}

/** Successful operation result. */
export interface OkStatus extends StatusBase {
  code: StatusCode.OK;
}

/** Failed operation result with any non-OK {@link StatusCode}. */
export interface NonOkStatus extends StatusBase {
  code: Exclude<StatusCode, StatusCode.OK>;
}

/** Structured success or failure carried across A11 boundaries. */
export type Status = OkStatus | NonOkStatus;

/** A direct value on success, or a structured status on failure. */
export type StatusOr<Type> = NonOkStatus | Type;

// Opaque native attachments share the structured details contract.
const payloadEncoder = new TextEncoder();
const payloadDecoder = new TextDecoder('utf-8', {fatal: true});
const PAYLOAD_B64_TABLE = new Int8Array(128).fill(-1);
{
  const alphabet =
    'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/';
  for (let i = 0; i < alphabet.length; i += 1) {
    PAYLOAD_B64_TABLE[alphabet.charCodeAt(i)] = i;
  }
}

function validStatusDetails(value: unknown, code: number): boolean {
  if (value === undefined) return true;
  if (!Array.isArray(value)) return false;
  let urls: Set<string> | null = null;
  let bytes = 0;
  for (let index = 0; index < value.length; index += 1) {
    const detail = value[index];
    if (!detail || typeof detail !== 'object' || Array.isArray(detail)) return false;
    const type = Object.getOwnPropertyDescriptor(detail, 'type');
    if (type !== undefined && !('value' in type)) return false;
    if (type?.value !== 'a11.status.payload') continue;
    const prototype = Object.getPrototypeOf(detail);
    if ((prototype !== Object.prototype && prototype !== null) ||
        Object.getOwnPropertySymbols(detail).length ||
        code === StatusCode.OK) return false;
    const fields = Object.getOwnPropertyDescriptors(detail);
    if (Object.keys(fields).length !== 3) return false;
    const typeField = fields.type;
    const urlField = fields.type_url;
    const valueField = fields.value;
    if (!typeField || !('value' in typeField) || !typeField.enumerable ||
        typeof typeField.value !== 'string' ||
        !urlField || !('value' in urlField) || !urlField.enumerable ||
        typeof urlField.value !== 'string' ||
        !valueField || !('value' in valueField) || !valueField.enumerable ||
        typeof valueField.value !== 'string') return false;
    const key = urlField.value;
    const encoded = valueField.value;
    if (urls === null) urls = new Set<string>();
    if (!key || key.length > 1024 || urls.size >= 64 || urls.has(key)) return false;
    urls.add(key);
    const keyBytes = payloadEncoder.encode(key);
    if (keyBytes.length > 1024 || payloadDecoder.decode(keyBytes) !== key) return false;
    const encodedLen = encoded.length;
    if (encodedLen > 1048576 || (encodedLen & 3) !== 0) return false;
    let padding = 0;
    if (encodedLen > 0 && encoded.charCodeAt(encodedLen - 1) === 61) {
      padding = encoded.charCodeAt(encodedLen - 2) === 61 ? 2 : 1;
    }
    const bodyEnd = encodedLen - padding;
    for (let i = 0; i < bodyEnd; i += 1) {
      const ch = encoded.charCodeAt(i);
      if (ch > 127 || PAYLOAD_B64_TABLE[ch]! < 0) return false;
    }
    if (padding > 0) {
      if (bodyEnd === 0) return false;
      const lastDigit = PAYLOAD_B64_TABLE[encoded.charCodeAt(bodyEnd - 1)]!;
      if ((lastDigit & (padding === 2 ? 15 : 3)) !== 0) return false;
    }
    bytes += (encodedLen >>> 2) * 3 - padding;
    if (bytes > 1048576) return false;
  }
  return true;
}

const hasOwn = Object.prototype.hasOwnProperty;

// 0 = not a Status, 1 = OK Status, 2 = non-OK Status.
function classifyStatus(val: unknown): 0 | 1 | 2 {
  if (typeof val !== "object" || val === null) return 0;
  try {
    if (!("code" in val) || !("message" in val)) return 0;
    const candidate = val as Record<string, unknown>;
    const code = candidate.code;
    if (
      typeof code !== "number" ||
      !Number.isInteger(code) ||
      code < StatusCode.OK ||
      code > StatusCode.UNAUTHENTICATED ||
      typeof candidate.message !== "string"
    ) {
      return 0;
    }
    for (const key in candidate) {
      if (
        hasOwn.call(candidate, key) &&
        key !== "code" &&
        key !== "message" &&
        key !== "details" &&
        key !== "cause"
      ) {
        return 0;
      }
    }
    if (candidate.payloads !== undefined) return 0;
    const details = candidate.details;
    if (details !== undefined && !validStatusDetails(details, code)) {
      return 0;
    }
    return code === StatusCode.OK ? 1 : 2;
  } catch {
    return 0;
  }
}

/** Return whether an unknown value has A11's Status shape. */
export const isStatus = (val: unknown): val is Status => {
  return classifyStatus(val) !== 0;
};

/** Narrow a Status to OK, or a StatusOr to its successful value. */
export function isOk(val: Status): val is OkStatus;

export function isOk<T>(val: StatusOr<T>): val is T;

export function isOk(val: unknown) {
  return classifyStatus(val) !== 2;
}

/** Return the failure from a StatusOr, or `null` when it contains a value. */
export function getError<T>(val: StatusOr<T>): NonOkStatus | null {
  return classifyStatus(val) === 2 ? (val as NonOkStatus) : null;
}

/**
 * Extract a successful value using the configured invalid-access policy.
 * Prefer {@link valueOrThrow} in application code because its failure mode is
 * explicit at the call site.
 */
export function getValue<T>(val: StatusOr<T>): T {
  if (_invalidStatusAccessBehaviour === InvalidStatusAccessBehaviour.THROW) {
    return valueOrThrow(val);
  }
  return valueOrTerminate(val);
}

/** Log a fatal status/message, abort Node when possible, and never return. */
export function terminate(message_or_status: Status | string): never {
  let paramIsStatus = isStatus(message_or_status);
  let codeRepr: string = "UNKNOWN";
  let message: string;
  if (paramIsStatus) {
    codeRepr = StatusCode[(message_or_status as Status).code];
    message = (message_or_status as Status).message;
  } else {
    message = message_or_status as string;
  }

  console.error(`[${codeRepr}] ${message}`);
  if (typeof process !== "undefined" && process.abort) {
    process.abort();
  }

  if (paramIsStatus) {
    throw new StatusException(message_or_status as Status);
  }

  throw new Error(message);
}

/**
 * JavaScript exception carrying the original structured A11 status.
 *
 * Most low-level APIs return {@link StatusOr} so expected failures stay in the
 * data flow. Use {@link valueOrThrow} or {@link throwForError} at an application
 * boundary when exception-style control flow is more convenient.
 */
export class StatusException extends Error {
  /** Clean copy of the status represented by this exception. */
  public _status: Status;

  constructor(status: Status, options?: ErrorOptions) {
    if (isOk(status)) {
      terminate(
        invalidArgumentError(
          "StatusException cannot be created for OK status.",
        ),
      );
    }
    if (options && options.cause && status.cause) {
      terminate(
        invalidArgumentError(
          "StatusException cannot have cause both set in status and options.",
        ),
      );
    }

    if (options && options.cause) {
      status = { ...status, cause: options.cause };
    }
    super(status.message, { ...options, cause: status.cause });

    const cleanStatus: Status = { code: status.code, message: status.message };
    if (status.details !== undefined) {
      cleanStatus.details = status.details;
    }
    if (status.cause !== undefined) {
      cleanStatus.cause = status.cause;
    }
    this._status = cleanStatus;
  }

  /** Return the structured status for forwarding to another A11 boundary. */
  status() {
    return this._status;
  }
}

/** Failure indicating that the caller or owning task stopped the work. */
export interface CancelledError extends NonOkStatus {
  code: StatusCode.CANCELLED;
}

/** Construct a CANCELLED status for cooperative cancellation. */
export const cancelledError = (
  message: string = kDefaultStatusMessages[StatusCode.CANCELLED],
  details?: object[],
  cause?: unknown,
): CancelledError => {
  const status: CancelledError = {
    code: StatusCode.CANCELLED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Narrow a Status/StatusOr to {@link CancelledError}. */
export function isCancelledError(val: Status): val is CancelledError;

export function isCancelledError<T>(val: StatusOr<T>): val is CancelledError {
  return isStatus(val) && (val as Status).code === StatusCode.CANCELLED;
}

/** Exception form of a CANCELLED status. */
export class CancelledException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.CANCELLED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.CANCELLED, message, details }, { cause });
  }
}

/** Failure for which no more specific portable code is known. */
export interface UnknownError extends NonOkStatus {
  code: StatusCode.UNKNOWN;
}

/** Narrow a Status/StatusOr to {@link UnknownError}. */
export function isUnknownError(val: Status): val is UnknownError;

export function isUnknownError<T>(val: StatusOr<T>): val is UnknownError {
  return isStatus(val) && (val as Status).code === StatusCode.UNKNOWN;
}

/** Construct an UNKNOWN status, usually at an unclassified error boundary. */
export const unknownError = (
  message: string = kDefaultStatusMessages[StatusCode.UNKNOWN],
  details?: object[],
  cause?: unknown,
): UnknownError => {
  const status: UnknownError = {
    code: StatusCode.UNKNOWN,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an UNKNOWN status. */
export class UnknownException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.UNKNOWN],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.UNKNOWN, message, details }, { cause });
  }
}

/** Failure indicating input that cannot be valid in any runtime state. */
export interface InvalidArgumentError extends NonOkStatus {
  code: StatusCode.INVALID_ARGUMENT;
}

/** Narrow a Status/StatusOr to {@link InvalidArgumentError}. */
export function isInvalidArgumentError(
  val: Status,
): val is InvalidArgumentError;
export function isInvalidArgumentError<T>(
  val: StatusOr<T>,
): val is InvalidArgumentError {
  return isStatus(val) && (val as Status).code === StatusCode.INVALID_ARGUMENT;
}

/** Construct an INVALID_ARGUMENT status for validation failures. */
export const invalidArgumentError = (
  message: string = kDefaultStatusMessages[StatusCode.INVALID_ARGUMENT],
  details?: object[],
  cause?: unknown,
): InvalidArgumentError => {
  const status: InvalidArgumentError = {
    code: StatusCode.INVALID_ARGUMENT,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an INVALID_ARGUMENT status. */
export class InvalidArgumentException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.INVALID_ARGUMENT],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.INVALID_ARGUMENT, message, details }, { cause });
  }
}

/** Failure indicating that work did not finish before its deadline. */
export interface DeadlineExceededError extends NonOkStatus {
  code: StatusCode.DEADLINE_EXCEEDED;
}

/** Narrow a Status/StatusOr to {@link DeadlineExceededError}. */
export function isDeadlineExceededError(
  val: Status,
): val is DeadlineExceededError;
export function isDeadlineExceededError<T>(
  val: StatusOr<T>,
): val is DeadlineExceededError {
  return isStatus(val) && (val as Status).code === StatusCode.DEADLINE_EXCEEDED;
}

/** Construct a DEADLINE_EXCEEDED status for timed operations. */
export const deadlineExceededError = (
  message: string = kDefaultStatusMessages[StatusCode.DEADLINE_EXCEEDED],
  details?: object[],
  cause?: unknown,
): DeadlineExceededError => {
  const status: DeadlineExceededError = {
    code: StatusCode.DEADLINE_EXCEEDED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a DEADLINE_EXCEEDED status. */
export class DeadlineExceededException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.DEADLINE_EXCEEDED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.DEADLINE_EXCEEDED, message, details }, { cause });
  }
}

/** Failure indicating that a requested action, node, or resource is absent. */
export interface NotFoundError extends NonOkStatus {
  code: StatusCode.NOT_FOUND;
}

/** Narrow a Status/StatusOr to {@link NotFoundError}. */
export function isNotFoundError(val: Status): val is NotFoundError;

export function isNotFoundError<T>(val: StatusOr<T>): val is NotFoundError {
  return isStatus(val) && (val as Status).code === StatusCode.NOT_FOUND;
}

/** Construct a NOT_FOUND status for a missing resource. */
export const notFoundError = (
  message: string = kDefaultStatusMessages[StatusCode.NOT_FOUND],
  details?: object[],
  cause?: unknown,
): NotFoundError => {
  const status: NotFoundError = {
    code: StatusCode.NOT_FOUND,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a NOT_FOUND status. */
export class NotFoundException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.NOT_FOUND],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.NOT_FOUND, message, details }, { cause });
  }
}

/** Failure indicating that a requested creation conflicts with existing state. */
export interface AlreadyExistsError extends NonOkStatus {
  code: StatusCode.ALREADY_EXISTS;
}

/** Narrow a Status/StatusOr to {@link AlreadyExistsError}. */
export function isAlreadyExistsError(val: Status): val is AlreadyExistsError;
export function isAlreadyExistsError<T>(
  val: StatusOr<T>,
): val is AlreadyExistsError {
  return isStatus(val) && (val as Status).code === StatusCode.ALREADY_EXISTS;
}

/** Construct an ALREADY_EXISTS status for duplicate creation. */
export const alreadyExistsError = (
  message: string = kDefaultStatusMessages[StatusCode.ALREADY_EXISTS],
  details?: object[],
  cause?: unknown,
): AlreadyExistsError => {
  const status: AlreadyExistsError = {
    code: StatusCode.ALREADY_EXISTS,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an ALREADY_EXISTS status. */
export class AlreadyExistsException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.ALREADY_EXISTS],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.ALREADY_EXISTS, message, details }, { cause });
  }
}

/** Failure indicating that an authenticated caller lacks authorization. */
export interface PermissionDeniedError extends NonOkStatus {
  code: StatusCode.PERMISSION_DENIED;
}

/** Narrow a Status/StatusOr to {@link PermissionDeniedError}. */
export function isPermissionDeniedError(
  val: Status,
): val is PermissionDeniedError;
export function isPermissionDeniedError<T>(
  val: StatusOr<T>,
): val is PermissionDeniedError {
  return isStatus(val) && (val as Status).code === StatusCode.PERMISSION_DENIED;
}

/** Construct a PERMISSION_DENIED status for an authorization failure. */
export const permissionDeniedError = (
  message: string = kDefaultStatusMessages[StatusCode.PERMISSION_DENIED],
  details?: object[],
  cause?: unknown,
): PermissionDeniedError => {
  const status: PermissionDeniedError = {
    code: StatusCode.PERMISSION_DENIED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a PERMISSION_DENIED status. */
export class PermissionDeniedException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.PERMISSION_DENIED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.PERMISSION_DENIED, message, details }, { cause });
  }
}

/** Failure indicating a queue, quota, memory, or capacity bound was reached. */
export interface ResourceExhaustedError extends NonOkStatus {
  code: StatusCode.RESOURCE_EXHAUSTED;
}

/** Narrow a Status/StatusOr to {@link ResourceExhaustedError}. */
export function isResourceExhaustedError(
  val: Status,
): val is ResourceExhaustedError;
export function isResourceExhaustedError<T>(
  val: StatusOr<T>,
): val is ResourceExhaustedError {
  return (
    isStatus(val) && (val as Status).code === StatusCode.RESOURCE_EXHAUSTED
  );
}

/** Construct a RESOURCE_EXHAUSTED status for bounded agent resources. */
export const resourceExhaustedError = (
  message: string = kDefaultStatusMessages[StatusCode.RESOURCE_EXHAUSTED],
  details?: object[],
  cause?: unknown,
): ResourceExhaustedError => {
  const status: ResourceExhaustedError = {
    code: StatusCode.RESOURCE_EXHAUSTED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a RESOURCE_EXHAUSTED status. */
export class ResourceExhaustedException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.RESOURCE_EXHAUSTED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.RESOURCE_EXHAUSTED, message, details }, { cause });
  }
}

/** Failure indicating that runtime state must change before retrying. */
export interface FailedPreconditionError extends NonOkStatus {
  code: StatusCode.FAILED_PRECONDITION;
}

/** Narrow a Status/StatusOr to {@link FailedPreconditionError}. */
export function isFailedPreconditionError(
  val: Status,
): val is FailedPreconditionError;
export function isFailedPreconditionError<T>(
  val: StatusOr<T>,
): val is FailedPreconditionError {
  return (
    isStatus(val) && (val as Status).code === StatusCode.FAILED_PRECONDITION
  );
}

/** Construct a FAILED_PRECONDITION status for an invalid lifecycle transition. */
export const failedPreconditionError = (
  message: string = kDefaultStatusMessages[StatusCode.FAILED_PRECONDITION],
  details?: object[],
  cause?: unknown,
): FailedPreconditionError => {
  const status: FailedPreconditionError = {
    code: StatusCode.FAILED_PRECONDITION,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a FAILED_PRECONDITION status. */
export class FailedPreconditionException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.FAILED_PRECONDITION],
    details?: object[],
    cause?: unknown,
  ) {
    super(
      { code: StatusCode.FAILED_PRECONDITION, message, details },
      { cause },
    );
  }
}

/** Failure indicating an operation was abandoned, often after a conflict. */
export interface AbortedError extends NonOkStatus {
  code: StatusCode.ABORTED;
}

/** Narrow a Status/StatusOr to {@link AbortedError}. */
export function isAbortedError(val: Status): val is AbortedError;
export function isAbortedError<T>(val: StatusOr<T>): val is AbortedError {
  return isStatus(val) && (val as Status).code === StatusCode.ABORTED;
}

/** Construct an ABORTED status for a failed transaction or exchange. */
export const abortedError = (
  message: string = kDefaultStatusMessages[StatusCode.ABORTED],
  details?: object[],
  cause?: unknown,
): AbortedError => {
  const status: AbortedError = {
    code: StatusCode.ABORTED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an ABORTED status. */
export class AbortedException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.ABORTED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.ABORTED, message, details }, { cause });
  }
}

/** Failure indicating that an offset, sequence, or value exceeds its range. */
export interface OutOfRangeError extends NonOkStatus {
  code: StatusCode.OUT_OF_RANGE;
}

/** Narrow a Status/StatusOr to {@link OutOfRangeError}. */
export function isOutOfRangeError(val: Status): val is OutOfRangeError;
export function isOutOfRangeError<T>(val: StatusOr<T>): val is OutOfRangeError {
  return isStatus(val) && (val as Status).code === StatusCode.OUT_OF_RANGE;
}

/** Construct an OUT_OF_RANGE status for invalid bounds or exhausted iteration. */
export const outOfRangeError = (
  message: string = kDefaultStatusMessages[StatusCode.OUT_OF_RANGE],
  details?: object[],
  cause?: unknown,
): OutOfRangeError => {
  const status: OutOfRangeError = {
    code: StatusCode.OUT_OF_RANGE,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an OUT_OF_RANGE status. */
export class OutOfRangeException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.OUT_OF_RANGE],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.OUT_OF_RANGE, message, details }, { cause });
  }
}

/** Failure indicating that this endpoint does not provide an operation. */
export interface UnimplementedError extends NonOkStatus {
  code: StatusCode.UNIMPLEMENTED;
}

/** Narrow a Status/StatusOr to {@link UnimplementedError}. */
export function isUnimplementedError(val: Status): val is UnimplementedError;
export function isUnimplementedError<T>(
  val: StatusOr<T>,
): val is UnimplementedError {
  return isStatus(val) && (val as Status).code === StatusCode.UNIMPLEMENTED;
}

/** Construct a status with code `UNIMPLEMENTED` for an unsupported capability. */
export const unimplementedError = (
  message: string = kDefaultStatusMessages[StatusCode.UNIMPLEMENTED],
  details?: object[],
  cause?: unknown,
): UnimplementedError => {
  const status: UnimplementedError = {
    code: StatusCode.UNIMPLEMENTED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a status with code `UNIMPLEMENTED`. */
export class UnimplementedException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.UNIMPLEMENTED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.UNIMPLEMENTED, message, details }, { cause });
  }
}

/** Failure indicating an A11 invariant or implementation defect. */
export interface InternalError extends NonOkStatus {
  code: StatusCode.INTERNAL;
}

/** Narrow a Status/StatusOr to {@link InternalError}. */
export function isInternalError(val: Status): val is InternalError;
export function isInternalError<T>(val: StatusOr<T>): val is InternalError {
  return isStatus(val) && (val as Status).code === StatusCode.INTERNAL;
}

/** Construct an INTERNAL status at an invariant boundary. */
export const internalError = (
  message: string = kDefaultStatusMessages[StatusCode.INTERNAL],
  details?: object[],
  cause?: unknown,
): InternalError => {
  const status: InternalError = {
    code: StatusCode.INTERNAL,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an INTERNAL status. */
export class InternalException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.INTERNAL],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.INTERNAL, message, details }, { cause });
  }
}

/** Failure indicating a transient service or network outage. */
export interface UnavailableError extends NonOkStatus {
  code: StatusCode.UNAVAILABLE;
}

/** Narrow a Status/StatusOr to {@link UnavailableError}. */
export function isUnavailableError(val: Status): val is UnavailableError;
export function isUnavailableError<T>(
  val: StatusOr<T>,
): val is UnavailableError {
  return isStatus(val) && (val as Status).code === StatusCode.UNAVAILABLE;
}

/** Construct an UNAVAILABLE status for a temporarily unreachable dependency. */
export const unavailableError = (
  message: string = kDefaultStatusMessages[StatusCode.UNAVAILABLE],
  details?: object[],
  cause?: unknown,
): UnavailableError => {
  const status: UnavailableError = {
    code: StatusCode.UNAVAILABLE,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an UNAVAILABLE status. */
export class UnavailableException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.UNAVAILABLE],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.UNAVAILABLE, message, details }, { cause });
  }
}

/** Failure indicating corrupted, incomplete, or irrecoverably lost data. */
export interface DataLossError extends NonOkStatus {
  code: StatusCode.DATA_LOSS;
}

/** Narrow a Status/StatusOr to {@link DataLossError}. */
export function isDataLossError(val: Status): val is DataLossError;
export function isDataLossError<T>(val: StatusOr<T>): val is DataLossError {
  return isStatus(val) && (val as Status).code === StatusCode.DATA_LOSS;
}

/** Construct a DATA_LOSS status for corrupt or incomplete boundary data. */
export const dataLossError = (
  message: string = kDefaultStatusMessages[StatusCode.DATA_LOSS],
  details?: object[],
  cause?: unknown,
): DataLossError => {
  const status: DataLossError = {
    code: StatusCode.DATA_LOSS,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of a DATA_LOSS status. */
export class DataLossException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.DATA_LOSS],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.DATA_LOSS, message, details }, { cause });
  }
}

/** Failure indicating that a caller's identity could not be verified. */
export interface UnauthenticatedError extends NonOkStatus {
  code: StatusCode.UNAUTHENTICATED;
}

/** Narrow a Status/StatusOr to {@link UnauthenticatedError}. */
export function isUnauthenticatedError(
  val: Status,
): val is UnauthenticatedError;
export function isUnauthenticatedError<T>(
  val: StatusOr<T>,
): val is UnauthenticatedError {
  return isStatus(val) && (val as Status).code === StatusCode.UNAUTHENTICATED;
}

/** Construct an UNAUTHENTICATED status for a missing or invalid identity. */
export const unauthenticatedError = (
  message: string = kDefaultStatusMessages[StatusCode.UNAUTHENTICATED],
  details?: object[],
  cause?: unknown,
): UnauthenticatedError => {
  const status: UnauthenticatedError = {
    code: StatusCode.UNAUTHENTICATED,
    message,
  };
  if (details !== undefined) {
    status.details = details;
  }
  if (cause !== undefined) {
    status.cause = cause;
  }
  return status;
};

/** Exception form of an UNAUTHENTICATED status. */
export class UnauthenticatedException extends StatusException {
  constructor(
    message: string = kDefaultStatusMessages[StatusCode.UNAUTHENTICATED],
    details?: object[],
    cause?: unknown,
  ) {
    super({ code: StatusCode.UNAUTHENTICATED, message, details }, { cause });
  }
}

/** Construct an OK status, optionally with a more specific message. */
export const okStatus = (message?: string): Status => ({
  code: StatusCode.OK,
  message: message ?? "OK",
});

/** Throw a code-specific StatusException if a Status/StatusOr is non-OK. */
export function throwForError<T>(val: StatusOr<T>): asserts val is T;

export function throwForError(val: Status) {
  if (isOk(val)) return;
  switch (val.code) {
    case StatusCode.CANCELLED:
      throw new CancelledException(val.message, val.details, val.cause);
    case StatusCode.UNKNOWN:
      throw new UnknownException(val.message, val.details, val.cause);
    case StatusCode.INVALID_ARGUMENT:
      throw new InvalidArgumentException(val.message, val.details, val.cause);
    case StatusCode.DEADLINE_EXCEEDED:
      throw new DeadlineExceededException(val.message, val.details, val.cause);
    case StatusCode.NOT_FOUND:
      throw new NotFoundException(val.message, val.details, val.cause);
    case StatusCode.ALREADY_EXISTS:
      throw new AlreadyExistsException(val.message, val.details, val.cause);
    case StatusCode.PERMISSION_DENIED:
      throw new PermissionDeniedException(val.message, val.details, val.cause);
    case StatusCode.RESOURCE_EXHAUSTED:
      throw new ResourceExhaustedException(val.message, val.details, val.cause);
    case StatusCode.FAILED_PRECONDITION:
      throw new FailedPreconditionException(
        val.message,
        val.details,
        val.cause,
      );
    case StatusCode.ABORTED:
      throw new AbortedException(val.message, val.details, val.cause);
    case StatusCode.OUT_OF_RANGE:
      throw new OutOfRangeException(val.message, val.details, val.cause);
    case StatusCode.UNIMPLEMENTED:
      throw new UnimplementedException(val.message, val.details, val.cause);
    case StatusCode.INTERNAL:
      throw new InternalException(val.message, val.details, val.cause);
    case StatusCode.UNAVAILABLE:
      throw new UnavailableException(val.message, val.details, val.cause);
    case StatusCode.DATA_LOSS:
      throw new DataLossException(val.message, val.details, val.cause);
    case StatusCode.UNAUTHENTICATED:
      throw new UnauthenticatedException(val.message, val.details, val.cause);
  }
}

const kOkStatusSingleton = okStatus();

/** Split a StatusOr into a status and optional successful value. */
export function getStatusAndValue<T>(val: StatusOr<T>): [Status, T | unknown] {
  if (!isOk(val)) {
    return [val as Status, undefined];
  }
  return [{ ...kOkStatusSingleton }, val];
}

/**
 * Return the successful value or throw a code-specific StatusException.
 *
 * @example Keep Status handling at an application boundary.
 * ```ts
 * try {
 *   const node = valueOrThrow(await AsyncNode.create('answer'));
 * } catch (error) {
 *   if (error instanceof StatusException) report(error.status);
 * }
 * ```
 */
export function valueOrThrow<T>(val: StatusOr<T>): T {
  const kind = classifyStatus(val);
  if (kind === 0) {
    return val as T;
  }
  if (kind === 2) {
    throwForError(val as Status);
  }
  return val as T;
}

/** Return the successful value or terminate the process on failure. */
export function valueOrTerminate<T>(val: StatusOr<T>): T {
  if (classifyStatus(val) === 2) {
    terminate(val as Status);
  }
  return val as T;
}

function isPromiseLike<T>(value: unknown): value is PromiseLike<T> {
  return (
    value !== null &&
    typeof value === "object" &&
    typeof (value as PromiseLike<T>).then === "function"
  );
}

/** Preserve a StatusException or convert an unknown thrown value to Status. */
export function statusFromUnknown(
  err: unknown,
  message?: string,
  code: StatusCode = StatusCode.UNKNOWN,
): NonOkStatus {
  const errorCode = code === StatusCode.OK ? StatusCode.UNKNOWN : code;
  try {
    if (isStatus(err) && err.code !== StatusCode.OK) return err;
    if (err instanceof StatusException) {
      const status = err.status();
      return isOk(status)
        ? { code: errorCode, message: message ?? "Unknown error.", cause: err }
        : status;
    }
    return {
      code: errorCode,
      message:
        message ?? (err instanceof Error ? err.message : "Unknown error."),
      cause: err,
    };
  } catch {
    // Even a hostile exception object (for example an Error subclass with a
    // throwing message getter) must not break the exception-to-Status boundary.
    return {
      code: errorCode,
      message: message ?? "Unknown error.",
      cause: err,
    };
  }
}

/** Run sync or async JavaScript and convert a rejection/throw into StatusOr. */
export function noexcept<T>(callback: () => T, message?: string): StatusOr<T>;

export function noexcept<T>(
  callback: () => Promise<T>,
  message?: string,
): Promise<StatusOr<T>>;

export function noexcept<T>(
  callback: () => T | Promise<T>,
  message?: string,
): StatusOr<T> | Promise<StatusOr<T>> {
  try {
    const result = callback();
    if (isPromiseLike(result)) {
      return Promise.resolve(result).catch((err) =>
        statusFromUnknown(err, message),
      );
    }
    return result;
  } catch (err) {
    return statusFromUnknown(err, message);
  }
}

/** Fetch without throwing, with common browser/network failures mapped to Status. */
export async function noexceptFetch(
  input: string | URL | globalThis.Request,
  init?: RequestInit,
): Promise<StatusOr<Response>> {
  try {
    return await globalThis.fetch(input, init);
  } catch (err) {
    if (
      typeof DOMException !== "undefined" &&
      err instanceof DOMException &&
      err.name === "AbortError"
    ) {
      return abortedError(err.message, [err], err);
    }
    if (err instanceof TypeError && err.message.includes("Failed to fetch")) {
      return internalError(
        `${err.message}. This is likely due to a network issue or CORS policy. Check console for more details.`,
        [],
        err,
      );
    }
    return statusFromUnknown(err, undefined, StatusCode.UNAVAILABLE);
  }
}

/** JSON representation shared by A11's HTTP and signalling boundaries. */
export interface StatusJson {
  /** Canonical numeric status code. */
  code: number;
  /** Human-readable outcome message. */
  message: string;
  /** Structured language-neutral details. */
  details: object[];
}

/** Convert a Status to its language-neutral HTTP/signalling JSON object. */
export function statusToJson(status: Status): StatusJson {
  return {
    code: status.code,
    message: status.message,
    details: status.details ? [...status.details] : [],
  };
}

/** Validate and decode a Status received from a JSON boundary. */
export function statusFromJson(value: unknown): StatusOr<Status> {
  try {
    if (typeof value !== "object" || value === null) {
      return invalidArgumentError("JSON does not contain a valid Status.");
    }
    const candidate = value as Record<string, unknown>;
    if (
      !Number.isInteger(candidate.code) ||
      (candidate.code as number) < StatusCode.OK ||
      (candidate.code as number) > StatusCode.UNAUTHENTICATED ||
      typeof candidate.message !== "string"
    ) {
      return invalidArgumentError("JSON does not contain a valid Status.");
    }
    const details = candidate.details ?? [];
    if (
      !Array.isArray(details) ||
      details.some((detail) => typeof detail !== "object" || detail === null)
    ) {
      return invalidArgumentError(
        "Status details must be an array of objects.",
      );
    }
    if (candidate.payloads !== undefined ||
        !validStatusDetails(candidate.details, candidate.code as number)) {
      return invalidArgumentError("Status details are malformed or exceed their bounds.");
    }
    return {
      code: candidate.code as StatusCode,
      message: candidate.message,
      details: details as object[],
    };
  } catch (error) {
    return invalidArgumentError(
      "JSON does not contain a readable Status.",
      [],
      error,
    );
  }
}

/** Map an HTTP response code to the nearest portable A11 outcome. */
export function statusCodeFromHttp(httpCode: number): StatusCode {
  if (httpCode >= 200 && httpCode < 300) return StatusCode.OK;
  switch (httpCode) {
    case 400:
      return StatusCode.INVALID_ARGUMENT;
    case 401:
      return StatusCode.UNAUTHENTICATED;
    case 403:
      return StatusCode.PERMISSION_DENIED;
    case 404:
      return StatusCode.NOT_FOUND;
    case 409:
      return StatusCode.ABORTED;
    case 429:
      return StatusCode.RESOURCE_EXHAUSTED;
    case 501:
      return StatusCode.UNIMPLEMENTED;
    case 503:
      return StatusCode.UNAVAILABLE;
    default:
      if (httpCode >= 400 && httpCode < 500) {
        return StatusCode.FAILED_PRECONDITION;
      }
      if (httpCode >= 500 && httpCode < 600) return StatusCode.INTERNAL;
      return StatusCode.UNKNOWN;
  }
}

/** Decode standard and A11-private WebSocket close codes. */
export function statusCodeFromWebSocket(closeCode: number): StatusCode {
  const privateCode = closeCode - 3999;
  if (closeCode === 1000) return StatusCode.OK;
  if (privateCode >= 1 && privateCode <= 15) {
    return privateCode as StatusCode;
  }
  if (closeCode === 4007) return StatusCode.UNAUTHENTICATED;
  switch (closeCode) {
    case 1001:
      return StatusCode.ABORTED;
    case 1002:
    case 1003:
    case 1007:
      return StatusCode.INVALID_ARGUMENT;
    case 1008:
      return StatusCode.PERMISSION_DENIED;
    case 1009:
      return StatusCode.RESOURCE_EXHAUSTED;
    case 1011:
      return StatusCode.INTERNAL;
    case 1012:
    case 1013:
      return StatusCode.UNAVAILABLE;
    default:
      return StatusCode.UNKNOWN;
  }
}

/** Encode a portable status as a standard or A11-private WebSocket close code. */
export function statusCodeToWebSocket(code: StatusCode): number {
  if (code === StatusCode.OK) return 1000;
  if (code >= StatusCode.CANCELLED && code <= StatusCode.DATA_LOSS) {
    return 3999 + code;
  }
  if (code === StatusCode.UNAUTHENTICATED) return 4007;
  return 4001;
}

/**
 * Converts a non-success Fetch response without parsing its body more than
 * once. A JSON A11 Status is preserved when the peer supplied one.
 */
export async function statusFromResponse(
  response: Response,
  operation: string = "HTTP request",
): Promise<Status> {
  let httpStatus: number;
  try {
    if (typeof response !== "object" || response === null) {
      return invalidArgumentError(`${operation} did not return a Response.`);
    }
    if (response.ok) return okStatus();
    httpStatus = response.status;
    if (!Number.isInteger(httpStatus)) {
      return dataLossError(`${operation} returned an invalid HTTP status.`);
    }
  } catch (error) {
    return statusFromUnknown(
      error,
      `${operation} returned an unreadable HTTP response.`,
      StatusCode.UNAVAILABLE,
    );
  }
  let body = "";
  try {
    body = await response.text();
  } catch (error) {
    return statusFromUnknown(
      error,
      `${operation} returned HTTP ${httpStatus}, and its response body could not be read.`,
      statusCodeFromHttp(httpStatus),
    );
  }
  if (body) {
    try {
      const decoded: unknown = JSON.parse(body);
      const parsed = statusFromJson(decoded);
      if (isStatus(parsed) && parsed.code !== StatusCode.OK) return parsed;
    } catch {
      // A plain-text response body is the error message used below.
    }
  }
  return {
    code: statusCodeFromHttp(httpStatus),
    message: body || `${operation} returned HTTP ${httpStatus}.`,
  };
}
