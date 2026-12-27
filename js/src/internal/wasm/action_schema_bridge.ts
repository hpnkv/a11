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

import {ActionPortSchema, ActionSchema} from '../../action_schema.js';
import {base64Decode, base64Encode} from '../../bytes.js';
import {fromRaw, toRaw} from './fragment_bridge.js';
import {schemaFromJson, type SchemaEntry}
  from '../../schema_json.js';
import {invalidArgumentError, isOk, type StatusOr} from '../../status.js';

/** Describe an SDK action using the C++ registry's JSON boundary shape. */
export function actionSchemaToBridge(schema: ActionSchema):
    StatusOr<Record<string, unknown>> {
  const portEntry = (port: ActionPortSchema) => ({
    name: port.name, type: port.type, description: port.description,
    required: port.required, unary: port.unary,
    json_schema: port.jsonSchema ? parseSchema(port.jsonSchema) : null,
  });
  const inputs: Array<Record<string, unknown>> = [];
  for (const port of schema.inputs.values()) {
    const autofills: Array<Record<string, unknown> | null> = [];
    for (let i = 0; i < port.autofills.length; i += 1) {
      const fragment = port.autofills[i]!;
      if (fragment === null) {
        autofills.push(null);
      } else {
        const raw = toRaw(fragment);
        if (!isOk(raw)) return raw;
        autofills.push(raw);
      }
    }
    inputs.push({...portEntry(port), autofills});
  }
  const outputs: Array<Record<string, unknown>> = [];
  for (const port of schema.outputs.values()) {
    outputs.push(portEntry(port));
  }
  const headers: Array<Record<string, unknown>> = [];
  for (const header of schema.headers.values()) {
    headers.push(header.defaultValue === null
      ? {name: header.name, description: header.description}
      : {
          name: header.name,
          description: header.description,
          default_base64: base64Encode(header.defaultValue),
        });
  }
  const outputToJsonField: Record<string, string> = {};
  for (const [key, value] of schema.outputToJsonField) {
    outputToJsonField[key] = value;
  }
  return {
    name: schema.name,
    description: schema.description,
    inputs,
    outputs,
    headers,
    output_to_json_field: outputToJsonField,
  };
}

function parseSchema(text: string): unknown {
  try { return JSON.parse(text) as unknown; }
  catch { return null; }
}

/** Decode a native action's full schema, including runtime-only defaults. */
export function actionSchemaFromBridge(value: Record<string, unknown>):
    StatusOr<ActionSchema> {
  const decoded = schemaFromJson(value as unknown as SchemaEntry);
  if (!isOk(decoded)) return decoded;
  if (Array.isArray(value.inputs)) {
    for (const entry of value.inputs) {
      if (typeof entry !== 'object' || entry === null) continue;
      const name = (entry as {name?: unknown}).name;
      if (typeof name !== 'string') continue;
      const port = decoded.inputs.get(name);
      if (port === undefined) continue;
      const autofills = (entry as {autofills?: unknown}).autofills;
      if (autofills === undefined) continue;
      if (!Array.isArray(autofills)) {
        return invalidArgumentError('Native input autofills must be an array.');
      }
      for (const fragment of autofills) {
        if (fragment === null) {
          port.autofills.push(null);
        } else if (typeof fragment === 'object' &&
            !Array.isArray(fragment)) {
          const raw = fromRaw(fragment as Record<string, unknown>);
          if (!isOk(raw)) return raw;
          port.autofills.push(raw);
        } else {
          return invalidArgumentError('Native input autofill is malformed.');
        }
      }
    }
  }
  if (Array.isArray(value.headers)) {
    for (const entry of value.headers) {
      if (typeof entry !== 'object' || entry === null) continue;
      const name = (entry as {name?: unknown}).name;
      const encoded = (entry as {default_base64?: unknown}).default_base64;
      if (typeof name !== 'string' || encoded === undefined) continue;
      if (typeof encoded !== 'string') {
        return invalidArgumentError('Native header default is malformed.');
      }
      const header = decoded.headers.get(name);
      if (header === undefined) continue;
      const bytes = base64Decode(encoded);
      if (!isOk(bytes)) return bytes;
      header.defaultValue = bytes;
    }
  }
  const valid = decoded.validate();
  return isOk(valid) ? decoded : valid;
}
