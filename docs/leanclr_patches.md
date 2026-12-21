# Local Upstream Fixes Applied to Optional LeanCLR (`mono-full`)

Base commit: `focus-creative-games/leanclr` branch `mono-full` commit `a448a57af98884d5706353ceb351b4ffe8efe32c`.

Because LeanCLR is an optional external build input (not vendored in this repository), the two ECMA-335 compliance bugs uncovered while booting a real Unity `6000.3.11f1` Naninovel title are documented below so external checkouts can be patched reproducibly:

## 1. Null `System.Type` custom attribute arguments (`CASystemType`)

- **File**: `src/runtime/bcl/mono/customattribute.cpp`
- **Locations**: `read_customattribute_elem_value()` (`case RtElementType::CASystemType` at ~lines 272–283 and boxed `CAObject` branch at ~lines 424–435).
- **Spec basis**: ECMA-335 II.23.3 — a `SerString` encoding `0xFF` represents a `null` `System.Type` reference (used e.g. by `[InitializeAtRuntime(0, null)]`).
- **Change**: Replace `if (!opt_type_name) RET_ASSERT_ERR(RtErr::BadImageFormat);` with returning `val = 0` / `obj = nullptr`.

## 2. Interface `InterfaceImpl` loading and transitive interface assignability

- **File**: `src/runtime/vm/class.cpp`
- **Locations**:
  - `Class::setup_interfaces_typedef()` (~lines 501–507):
    Change `if (!klass->parent)` to `if (!klass->parent && !is_interface(klass))`.
    Per ECMA-335 II.22.37, interfaces have `Extends = null` (`klass->parent == nullptr`) yet still declare base interfaces in the `InterfaceImpl` table. Without this fix, every interface reports `interface_count == 0` and fails `Type.IsAssignableFrom`.
  - `Class::is_assignable_from_generic_interface()` (~lines 2326–2342) and `Class::is_assignable_from_interface()` (~lines 2358–2365):
    Recurse via `is_assignable_from(iface, to_class)` so transitive interface hierarchies (e.g. `IAudioManager : IEngineService<AudioConfiguration>` where `IEngineService<T> : IEngineService`) resolve as assignable. Cycle safety is already provided by `s_active_assignability_checks`.
