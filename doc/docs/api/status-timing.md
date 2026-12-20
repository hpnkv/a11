# Status & timing

A11's error and time types. Native failures cross the boundary as
[`StatusException`][a11.status.StatusException] with structured details
preserved.

## Error boundaries

An A11 status contains a canonical code, message, and structured details.
Actions, nodes, sessions, stores, and transports retain that status through
asynchronous cleanup and remote propagation. Python wait methods and
`consume()` raise `StatusException` for a non-OK result, preserving the original
status for code-based handling.

A unary read reaches success through the node's final marker and OK closure.
Streaming iteration can end at a clean close after yielding independent
values. An abort exposes the non-OK status in either case. An action's
completion status separately reports the operation and its output cleanup.

A status can also travel as application data in a status chunk with media type
`application/x-a11-status`. This representation is used for dispatch,
completion, node abort, and closure records. It remains separate from ordinary
serialization because a non-OK `StatusOr` represents an error rather than a
value.

## Opaque native attachments

Status JSON contains `code`, `message`, and `details`. Opaque native Abseil
attachments travel as objects in the same `details` array:

```json
{"type":"a11.status.payload","type_url":"example/binary","value":"AP8="}
```

`type_url` identifies the native attachment; `value` is its canonical base64
encoding. C++ restores the original bytes with `MakeStatus` or `StatusFromJson`.
Python and JavaScript retain these entries alongside application detail objects.
The concatenated MessagePack status record remains `(code, message, details)`
and carries the same attachments. A11's own structured-details attachment is
emitted as its detail objects without a duplicate base64 entry.

A non-OK status may carry up to 64 opaque entries, with distinct type URLs of
1–1024 UTF-8 bytes, at most 1 MiB of base64 per entry and 1 MiB of decoded bytes
in total. Empty attachments are valid. Duplicate URLs, invalid base64, malformed
entries, and attachments on an OK status are rejected. Malformed bytes stored
under A11's own details type URL can travel as an opaque entry when no ordinary
detail objects conflict with that attachment.

## Status

::: a11.status.Status

::: a11.status.StatusCode

::: a11.status.StatusException

## Timing

::: a11.timing.Duration

::: a11.timing.Time
