# SwagScriptCore

The language on its own: lexer, parser, compiler, VM, paths and the file system interface. No engine.

## Building it

| Where | How |
|---|---|
| Unreal | An Unreal module (`SwagScriptCore.Build.cs`), depends on Core only. |
| Anywhere else | Define `SWAG_STANDALONE` and compile every `.cpp` in `Private/` with C++20. `tests/build.sh` (at the repository root) does exactly this and runs the tests; so does the root `CMakeLists.txt`. |

`SwagPlatform.h` is the only place the base types come from. In Unreal it includes `CoreMinimal.h`. With
`SWAG_STANDALONE` it includes `Public/Standalone/SwagStandalone.h`, the same names (`TArray`, `FString`, `FName`,
`TMap`, `TFunction`...) built on the standard library.

**The rule:** core code uses only what `SwagStandalone.h` provides. If the core needs something new from Unreal,
add a standard-library version to `SwagStandalone.h` in the same change, so the tests (and other engines) keep
building. Anything engine-specific (files on a real disk, reflection, delegates, UObjects) belongs in the
engine's own module, not here.

`FSwagDiskFileSystem` is Unreal-only (it uses Unreal's file APIs). A standalone build implements
`ISwagFileSystem` itself, for example with `std::filesystem`.

## Connecting a game

| Interface | Header | Used by |
|---|---|---|
| `ISwagSchema` | `SwagCompiler.h` | The compiler (what devices and functions exist) and tools (`DescribeMethod`). |
| `ISwagHost` | `SwagVM.h` | The VM while running: device calls, `print`, runtime errors. |
| `ISwagFileSystem` | `SwagFileSystem.h` | `import`, and anything that reads or writes files. |

Only the first few functions of each are required. The rest have defaults and add features when a game wants
them: handle devices (`CallHandle`, `IsHandleAlive`, `DescribeHandle`: devices known by number, like entities),
`find` by name (`FindDevice`), events scripts announce (`EmitEvent`), typed handler filters (`IsDeviceOfType`),
and type checking of devices (`DescribeType`, `DeviceType`, `SelfType`, `HasClosedTypes`).

Unreal implements the first two in `USwagScriptSubsystem`, reading Blueprint functions by reflection.
An engine without reflection fills an `FSwagNativeDevices` table (`SwagBindings.h`) with C++ lambdas: it is an
`ISwagSchema` already, and its `Call` is what `ISwagHost::CallMethod` forwards to.

## Running a program

`FSwagRunner` runs one compiled program. Call `Tick(DeltaSeconds, Budget, Host)` once a frame.

- The top-level code runs first. `on begin` starts once it has finished; `when tick` the frame after that.
- `Emit(Device, Event)` starts `when device.event` handlers and wakes `await`s. `Emit(Device, Event, Args, Host)`
  does it for any device with the event's values (handlers declared `when me.hit(other)` get them).
- `Call(Function, Args, Result, Error, Host)` runs one of the program's exported functions to the end, now: how
  another script's `door.open(me)` reaches this one (the host forwards `CallHandle` to it).
- `GetActiveLines` says which line each fiber is on (for a running-line highlight).
- `SetStepLines(true)` runs one source line per fiber per `Tick` (slow motion, stepping).
- A device call can hand back a collection: inside `CallMethod`, `SwagHeap::NewArray(items)` and
  `SwagHeap::NewMap(pairs)` build one on the calling program's heap (`SwagMap::Set/Find` edit a map).

## How it runs

The VM is register-based, like Lua's: each call gets a window of registers on its fiber's stack (parameters,
then locals, then temporaries), and instructions name registers directly, so `x = a + b` is one `Add`.
Operands written RK can also be a constant, so literals cost nothing to load. `ESwagOp` in `SwagCompiler.h`
documents every instruction; `Swag::Disassemble(Program)` prints a compiled program, one instruction per line.

Values (`FSwagValue`) are 16 bytes: a type tag and one 8-byte payload. Strings are shared and reference counted;
arrays and structs live on the runner's heap and are freed by its mark-and-sweep collector.

## Types

SwagScript is gradually typed. The compiler works out the type of every value it can and reports mistakes
before the program runs:

- A variable keeps the type it's first given (`x is 1` then `x = "one"` is an error). One that starts as `null`
  takes the type of the next value it's given, and can still be null.
- An array holds one type. Ints and floats don't mix: write `1.0`.
- Ints, floats, bools and colors can't be null; strings, devices, structs, enums and arrays can.
- Typed parameters, results and struct fields are checked; an int is fine where a float goes (it becomes 1.0).
- Conditions need true or false; operators need sides they work on.
- Untyped parameters (`void flash(light)`) take any value. Values the compiler can't see into - those, `me`,
  device results - are checked when they're stored somewhere typed (the `CheckType` instruction).

Where both sides are certainly ints or floats, the compiler emits unchecked instructions (`AddII`, `LtJumpII`...).

`tests/bench.sh` measures the VM. Instruction counts are part of the game (each computer runs a set
number per tick), so a compiler change that needs fewer instructions makes programs "faster" in game too.

## To do

- **String building.** Interpolation still makes a temporary string per part and formats numbers with printf.
  1. Append every part straight into one buffer, with a hand-written int/float formatter (about 2x).
  2. `s += x` appends in place when the string has one owner (reference count 1), instead of copying it.
  3. Maybe: short strings (up to 7 characters) stored inside the value, with no allocation.
