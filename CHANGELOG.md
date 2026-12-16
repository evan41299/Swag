# Changelog

## Unreleased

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
