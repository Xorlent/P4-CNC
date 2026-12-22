# Configuration parser

P4-CNC uses a small YAML-style parser for its configuration.  It supports
indentation-based sections, scalar keys, quoted strings, integers, floats, and
booleans; full YAML features such as anchors, aliases, and complex types are
not implemented.  Comments and blank lines are ignored.

## Pipeline

1. The tokenizer (`Tokenizer.h` / `Tokenizer.cpp`) splits the in-memory file
   into tokens containing indentation, key, optional value, and token kind.
   Keys and string values reference the original buffer.
2. The parser (`Parser.h` / `Parser.cpp`) enumerates tokens hierarchically
   using `moveNext`, `enter`, and `leave`, and can skip unknown sections.
3. `ParserHandler` (`ParserHandler.h`) connects the parser to `Configurable`
   objects: it enters known sections, ignores unknown sections, and maps values
   to fields through the appropriate `HandlerBase` overloads.
4. After parsing, `afterParse()` runs on configurable objects and `validate()`
   checks the completed tree.

The resulting in-memory tree is the active machine configuration.
`Generator` and `JsonGenerator` can serialize it back to YAML or JSON for
configuration dumps and WebUI views.
