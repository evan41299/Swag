# Changelog

## Unreleased

- **`FSwagRunner::SetArg`**: change a running program's arg (live tuning from an editor's inspector).
- **`this`** is a synonym for `me` (same token in the lexer): `print this`, `when this.hit`.
- **`when me.event`**: a handler on the device running the program (`FSwagRunInputs::Me`), so one script
  can be attached to many entities. Stored as device `SwagEvents::MeDevice` ("me"); `FSwagRunner::Emit`
  matches it against the runner's `me`. `await me.event` is not supported yet.

## v5

Baseline, extracted from the Unreal SwagScript plugin (`Swag-full-v5`): portability layer
(`SwagPlatform.h`, `SWAG_STANDALONE`), `FSwagNativeDevices`, running-line support, `on begin` ordering,
`color` as a declarable type.
