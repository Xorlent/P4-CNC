# Configuration handlers

`Configuration::HandlerBase` is the interface used by all configuration
passes.  A configurable declares its fields once in
`group(Configuration::HandlerBase&)`, and each handler decides what to do with
them.

## Passes

- `ParserHandler`: builds the configuration object tree from `config.yaml`,
  matching YAML keys to registered sections and factories.
- `Validator`: walks the tree and calls `validate()` on each configurable.
  Assertions should explain what is wrong and how to fix it.
- `AfterParse`: calls `afterParse()` for fixups that need the complete tree.
- `RuntimeSetting`: handles `$section/key=value` settings by matching paths in
  the tree.
- `Generator` / `JsonGenerator`: walks the tree to write YAML or JSON output
  (used for configuration dumps and WebUI settings).
- `LegacySettingHandler`: maps registered GRBL-style `$nnn` settings to
  configuration fields.
- `Completer`: enumerates valid setting names for autocomplete.

## Declaring fields

`handler.item("name", _field)` maps a YAML scalar to a member.  Common overloads
in `HandlerBase.h` cover booleans, signed and unsigned integers, floats,
strings, pins (`Pin`, `InputPin`, `EventPin`), `IPAddress`, enums, axes, and
vectors such as speed maps.  Optional bounds can be passed; `item_strict`
rejects out-of-range values instead of clamping where supported.

`handler.section("name", _ptr)` enters a child configurable.  Factory helpers
in `GenericFactory` use `enterFactory`/`enterSection` to create and enter
registered implementations.

## Guidelines

- Provide defaults in constructors unless a value depends on other parsed
  fields.
- Validate in `validate()` with clear error messages.
- Keep `group()` safe to call repeatedly during different passes.
- Keep mappings direct; no RTTI is available on ESP32, so handlers rely on
  virtual `group()` traversal.
