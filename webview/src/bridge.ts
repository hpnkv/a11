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

/**
 * The webview obtains tool schemas from the host through `listActions`
 * and sends requests back through `runAction`.
 */

/** One port of an action exposed by the host. */
export interface PortDescriptor {
  name: string;
  type: string;
  required: boolean;
  unary: boolean;
  description?: string;
  /** Optional JSON Schema for the port's value. */
  schema?: Record<string, unknown>;
  /** An output for the user to read, never to be shown to the model. */
  user_facing?: boolean;
}

export interface ActionDescriptor {
  name: string;
  description: string;
  inputs: PortDescriptor[];
  outputs: PortDescriptor[];
  /** Output port → JSON field of the assembled result (`$` for the whole value). */
  output_to_json_field?: Record<string, string>;
}

/** Connection + provider config the page needs, from `A11Settings` / backend. */
export interface A11Config {
  url: string;
  provider: string;
  model: string;
  apiKey: string;
  baseUrl: string;
  allowedTools: string[];
  /** Product name reported by the editor. */
  ide: string;
  /** That IDE's version, e.g. "2026.1". */
  ideVersion: string;
  /** The open project's name, as the IDE shows it. */
  projectName: string;
  /** Its base directory; null for a project without a single root. */
  projectPath: string | null;
}

/**
 * One record about one range of one file, as the review flow produces it — on
 * `comments` when it carries a comment, on `patches` when it carries a patch.
 *
 * The two ports are one suggestion split in half so the sentence need not wait for
 * the diff, and `id` is what the IDE puts back together. Lines and columns are
 * 0-based, `end_column` exclusive — `ide__get_error_highlights`' own numbers
 * for a reported range, the model's for a range it found itself.
 */
export interface HighlightNote {
  path: string;
  /**
   * What the flow called the suggestion this record belongs to. A comment and the
   * patch that fixes the same thing share one; a record with no id stands alone.
   */
  id?: string;
  /**
   * Whether the IDE reported this range or the model found it itself. The two are
   * underlined differently in the editor, since a found range has no squiggle of
   * the IDE's own underneath it.
   */
  origin?: 'reported' | 'found';
  /** Short enough for a popup; may be empty when there is only a patch. */
  comment?: string;
  /** A unified diff in the form `ide__apply_patch` takes; may be empty. */
  patch?: string;
  start_line: number;
  start_column: number;
  end_line: number;
  end_column: number;
}

/** The host returns JSON for structured data and plain text for Flow. */
export interface HostBridge {
  hello(): Promise<string>;
  listActions(): Promise<string>;
  runAction(name: string, inputs: unknown): Promise<string>;
  getConfig(): Promise<string>;
  readFlow(name: string): Promise<string>;
  highlightFlow(source: string): Promise<string>;
  requestFlowLanguage(request: unknown): Promise<string>;
  suggestOnHighlight(note: HighlightNote): Promise<string>;
  clearSuggestions(path: string): Promise<string>;
}

export interface HostCapabilities {
  protocol: 'a11.ide-webview/v1';
  host: string;
  capabilities: {
    flowLanguage: boolean;
    incrementalActions: boolean;
    typedValues: boolean;
  };
}

declare global {
  interface Window {
    /** Host selection for chat, actions or the Flow runner. */
    __A11_VIEW?: string;
  }
}

let installed: HostBridge | undefined;

/**
 * Say which editor this is running in. Called once, by the host's entry point,
 * before anything is mounted.
 */
export function setHost(bridge: HostBridge): void {
  installed = bridge;
}

/** Versioned host capabilities; unavailable features remain explicit. */
export async function hello(): Promise<HostCapabilities> {
  return JSON.parse(await raw().hello()) as HostCapabilities;
}

function raw(): HostBridge {
  if (!installed) throw new Error('No A11 editor bridge has been installed.');
  return installed;
}

/** The IDE-exposed actions and their schemas. */
export async function listActions(): Promise<ActionDescriptor[]> {
  return JSON.parse(await raw().listActions()) as ActionDescriptor[];
}

/**
 * Run one IDE action by name, passing its inputs keyed by port name (a list for
 * a streaming port); returns the action's parsed JSON result.
 */
export async function runAction(
  name: string,
  inputs: Record<string, unknown>,
): Promise<unknown> {
  return JSON.parse(await raw().runAction(name, inputs));
}

/** Backend URL and provider config for the chat session. */
export async function getConfig(): Promise<A11Config> {
  return JSON.parse(await raw().getConfig()) as A11Config;
}

/** Read bundled Flow source by name, without the directory or extension. */
export async function readFlow(name: string): Promise<string> {
  return raw().readFlow(name);
}

/** Native Flow semantic tokens for source shown outside an editor document. */
export async function highlightFlow(
  source: string,
): Promise<Array<{start: number; end: number; kind: string}>> {
  const answer = JSON.parse(await raw().highlightFlow(source)) as {
    tokens?: Array<{start: number; end: number; kind: string}>;
  };
  return answer.tokens ?? [];
}

/** One native Flow-language request, preserving the service's versioned envelope. */
export async function requestFlowLanguage(request: unknown): Promise<unknown> {
  return JSON.parse(await raw().requestFlowLanguage(request));
}

/**
 * Attach a comment or patch to its source range. A matching suggestion ID
 * joins both records in the editor.
 */
export async function suggestOnHighlight(note: HighlightNote): Promise<void> {
  await raw().suggestOnHighlight(note);
}

/**
 * Drop the suggestions of a previous run: one file's, or every one of them when
 * `path` is omitted. A run replaces what the last one left rather than piling on
 * top of it.
 */
export async function clearSuggestions(path?: string): Promise<void> {
  await raw().clearSuggestions(path ?? '');
}
