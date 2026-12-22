# GenericFactory

`Configuration::GenericFactory<BaseType>` creates named objects from YAML keys
for families with multiple implementations (motors, spindles, kinematics,
modules).

Each base type has its own factory:

```cpp
using MotorFactory = Configuration::GenericFactory<Motor>;
```

Template instantiations do not share static state, so motor, spindle, and other
factories keep separate registrations.

## Registration

Register derived types in a `.cpp` file inside an anonymous namespace:

```cpp
namespace {
    MotorFactory::InstanceBuilder<StandardStepper> registration("standard_stepper");
}
```

The derived class is constructed with the matching name and handles its own
fields through `group()`.

Registration uses a global builder object whose constructor adds the
name-to-builder mapping before configuration parsing.  The anonymous namespace
prevents duplicate-symbol link collisions.

## Lookup

During parsing, `factory(handler, _ptr)` selects the builder whose name matches
an uninitialized YAML section, creates the object, and enters it.  The vector
overload `factory(handler)` handles repeated sections for families such as
spindles and modules.

`DependentInstanceBuilder<Derived, Dependency>` creates a dependency object for
each registered instance.

Factories avoid hard dependencies between derived classes, simplifying
compilation and merging.  `GenericFactory` is an implementation of the
[abstract factory pattern](https://en.wikipedia.org/wiki/Abstract_factory_pattern).
