# json-streaming-parser (vendored)

Vendored copy of Json Streaming Parser 1.0.5 by Daniel Eichhorn
(https://github.com/squix78/json-streaming-parser, MIT license), used by
`$HTTP/COMMAND` in `src/WebUI/HttpCommand.cpp`.

P4-CNC modifications (2026):

- strict JSON validation with explicit error reporting and `finish()` checks,
- bounded nesting depth and token length with error reporting instead of
  silent truncation or out-of-bounds access,
- correct `\uXXXX` decoding including surrogate pairs and UTF-8 output,
- `std::string_view` listener callbacks without an Arduino `String`
  dependency,
- reset and null-listener handling fixes.

See `LICENSE` and `NOTICE` for attribution and license details.
