# Changelog

## Unreleased

- **Scripts are devices.** A program's top-level functions (not `_private` ones) can be called by other programs on
  the device it runs on: `door.open(me)` runs `Entity open(Entity by)` in the door's program right away and hands
  back its result. `FSwagRunner::Call(Function, Args, Result, Error, Host)` runs one: a fresh call stack, this
  program's globals and `me`. Inside a running program's host call it spends that program's instruction budget and
  counts toward `FSwagRunnerLimits::MaxScriptCalls` (16); from outside it gets `CallBudget`. `async` functions,
  and functions that wait, can't be called this way. An error inside comes back to the caller with both
  programs' lines; the callee keeps running. Arrays and maps are copied onto the receiving program's heap
  (`FSwagArray::Owner`); structs can't cross yet.
- **Handle devices.** `FSwagValue::MakeHandle(uint64)`: a device the host knows by number (an entity), next to
  named devices. `ISwagHost` gains `CallHandle`, `IsHandleAlive`, `DescribeHandle` (how it prints) and
  `FindDevice` (`find "name"`), all with defaults, so name-only hosts are unchanged. `?.` and `??` treat a handle
  that's gone as missing; `isValid` asks the host.
- **Events with values.** `event opened(Entity by)` declares one; `emit opened(who)` announces it (only the
  program's own events), through `ISwagHost::EmitEvent`. Handlers take values: `when me.hit(other)`,
  `when door.opened(by)` - fewer than the event gives is fine. A typed device parameter filters:
  `when me.enter(Player p)` only runs for Players (`ISwagHost::IsDeviceOfType`). `when <variable>.event` listens
  to whatever device the variable holds when the event comes (`FSwagHandler::Global`).
  `FSwagRunner::Emit(Device, Event, Args, Host)`; `ListenedDevices(Event)` lists what such handlers watch.
  New op `EmitEvent`; keywords `event`, `emit`.
- **Script types.** `Swag::Interface(Ast)` lists what a script offers (functions, events), from its tree alone.
  `ISwagSchema::DescribeType` / `DeviceType` / `SelfType` / `HasClosedTypes` (optional) let the compiler check
  calls on typed devices (`arg Door door; door.opne()` - did you mean open?), their argument counts and types,
  result types, event names and handler values. `FSwagProgram::Interface`, `FindExport`;
  `FSwagFunction::bExported/bAsync`; `FSwagFunctionInfo::bAsync/RequiredParams`. `FSwagParamInfo` and
  `FSwagFunctionInfo` moved to SwagCompiler.h.
- **Typed args without defaults.** `arg int count` starts at 0; `arg Door door` is a device arg, null until set
  (`FSwagArgSpec::Type`, `TypeName`). `SetArg` accepts a device or null for one.
- Values copy as one 16-byte block (a little faster); `FSwagValue::Aux` uses padding.

- **Maps.** `["gold": 10, "wood": 3]` literals, `[:]` for an empty one, `map<string, int>` types (nest them:
  `map<string, map<string, int>>`; plain `map` is `map<any, any>`). Keys are strings, ints, bools, enum values
  or devices; a missing key reads as null (`m["x"] ?? 0`), and storing null removes the key. Pairs keep
  insertion order (deterministic `foreach`, printing and saving). New value type `FSwagValue::EType::Map`
  (an `FSwagArray` with `bMap`: pairs in `Items`, a hash index in `Slots`), helpers in `SwagMap`.
  Ops `MakeMap`, `ForItem`, `ForPair`; `Index`/`SetIndex`/`Len` accept maps.
- **`foreach k, v in m`** (key, value) and **`foreach i, x in xs`** (index, item). A map is walked in place,
  so removing pairs inside the loop is safe.
- **Builtins** `has(m, key)`, `keys(m)`, `values(m)`; `count`, `remove` (by key) and `copy` work on maps;
  `add` on a map is a compile error pointing at `m[key] = value`. Struct fields typed `map<...>` (or
  defaulting to `[:]`) start as their own empty map.
- **`SwagHeap::NewArray` / `NewMap`**: a host can return arrays and maps from `ISwagHost::CallMethod`; they
  go on the calling runner's heap and are GC roots until the call returns. Past the heap limit the call
  fails with "Out of memory".
- Indexing a value of unknown type accepts any key type (it may be a map); the runtime checks.
- **`FSwagRunner::SetArg`**: change a running program's arg (live tuning from an editor's inspector).
- **`this`** is a synonym for `me` (same token in the lexer): `print this`, `when this.hit`.
- **`when me.event`**: a handler on the device running the program (`FSwagRunInputs::Me`), so one script
  can be attached to many entities. Stored as device `SwagEvents::MeDevice` ("me"); `FSwagRunner::Emit`
  matches it against the runner's `me`. `await me.event` is not supported yet.

## v5

Baseline, extracted from the Unreal SwagScript plugin (`Swag-full-v5`): portability layer
(`SwagPlatform.h`, `SWAG_STANDALONE`), `FSwagNativeDevices`, running-line support, `on begin` ordering,
`color` as a declarable type.
