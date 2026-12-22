# Configuration system overview

P4-CNC uses a YAML-style configuration parsed at startup from `config.yaml` on
LittleFS.  The implementation is split into:

- [Parser.md](Parser.md): tokenizer, parser, and tree enumeration.
- [ConfigurationHandlers.md](ConfigurationHandlers.md): passes that build,
  validate, query, and generate configuration.
- [GenericFactory.md](GenericFactory.md): registration of named motor, spindle,
  and other implementations.

## Configurable classes

Most configurable classes derive from `Configuration::Configurable` and
implement:

- `void group(Configuration::HandlerBase& handler)`: declares fields with
  `handler.item(...)` and child sections with `handler.section(...)`.
- `void validate() override`: checks required fields and reports clear errors
  with `Assert(...)`.

Defaults normally live in the constructor.  Use `afterParse()` only when a
value depends on other fields parsed after construction.

`group()` is called by every configuration pass, so one declaration supports
parsing, validation, runtime settings, and YAML/JSON generation.  Structural
classes such as axes are simple containers; families with multiple
implementations (motors, spindles, kinematics) use a factory.

Example:

```cpp
class Example : public Configuration::Configurable {
public:
    void group(Configuration::HandlerBase& handler) override {
        handler.item("enabled", _enabled);
    }

    void validate() override {
        Assert(!_requiredPin.undefined(), "required_pin must be configured");
    }

private:
    bool _enabled = false;
    Pin  _requiredPin;
};
```

Factory implementations register in their `.cpp` file inside an anonymous
namespace:

```cpp
namespace {
    MotorFactory::InstanceBuilder<StandardStepper> registration("standard_stepper");
}
```

The class must be constructible with `(const char* name)` for factory-built
types.  Registration creates a global builder object; its name is matched
against the YAML key during parsing.

The design avoids RTTI (`dynamic_cast` is unavailable on ESP32).  Each pass
walks the object tree through virtual `group()` calls; configuration trees are
small enough that this is fast in practice.

## Configuration file

- Loaded from LittleFS as `config.yaml` by default; `$Config/Filename` changes
  the name.
- Upload through the WebUI `/files` page or serial XMODEM (`$XR=config.yaml`),
  then restart the controller.
- On a panic reboot, `config.yaml` is skipped and the built-in default
  configuration is loaded in `ConfigAlarm`.
- Supported sections for this ESP32-P4 build are listed in
  [../../docs/P4-CONFIGURATION.md](../../docs/P4-CONFIGURATION.md).
