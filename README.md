# Swag

A small, beginner-friendly scripting language for games: a lexer, parser, compiler and register-based
fiber VM in about 8,000 lines of C++20, with no dependencies.

```
lamp.level = 2

when lamp.toggled
    print "toggled! on = {lamp.isOn}"

on begin
    foreach i in [1, 2, 3]
        lamp.toggle
        wait 500ms
```

The core knows nothing about any engine. A game describes its **devices** (things scripts can talk to)
and runs programs; Swag does the rest. It currently ships in two engines:

| Engine | How it embeds Swag |
|---|---|
| [engine](https://github.com/evan41299/engine) (raylib + EnTT) | git submodule at `extern/swag`, built with CMake |
| Unreal (SwagScript plugin) | `SwagScriptCore` is an Unreal module; devices come from Blueprint reflection |

## Layout

```
SwagScriptCore/   the language (an Unreal module as-is: Build.cs + Public/ + Private/)
  README.md       architecture, the three interfaces an engine implements, types, VM notes
tests/            core test suite + VM benchmark (build.sh / bench.sh, or via CMake)
editor/swag/      TextMate bundle: syntax colouring in Rider and VS Code
examples/         sample scripts (written against the Unreal plugin's devices)
CMakeLists.txt    standalone build: target swag::core
```

## Embedding

**CMake** (any engine):

```cmake
add_subdirectory(extern/swag)   # git submodule add https://github.com/evan41299/Swag.git extern/swag
target_link_libraries(my_game PRIVATE swag::core)
```

`swag::core` defines `SWAG_STANDALONE`, so Unreal's base types (`TArray`, `FString`, `FName`...) come from
`SwagScriptCore/Public/Standalone/SwagStandalone.h`. That header also defines a few global macros
(`TEXT`, `check`), so include Swag headers last, and only in the files that talk to Swag.

**Unreal:** put this repository anywhere under the plugin's `Source/` folder (for example
`Plugins/SwagScript/Source/Swag/`). Unreal finds the module by `SwagScriptCore/SwagScriptCore.Build.cs`
and only compiles files inside that folder, so `tests/` and `editor/` are ignored.

Then implement `ISwagSchema`, `ISwagHost` and `ISwagFileSystem` (or fill an `FSwagNativeDevices` table);
`SwagScriptCore/README.md` explains each one.

## Developing Swag

```bash
cmake -B build && cmake --build build && ctest --test-dir build   # or: tests/build.sh
tests/bench.sh                                                      # VM benchmarks
```

Building Swag on its own (top level) uses strict warnings with `-Werror`; embedded, it builds quietly.
**The rule** (from the core README): core code only uses what `SwagStandalone.h` provides, so every
engine keeps building.

Every language change needs a test in `tests/core_tests.cpp`. See `CHANGELOG.md` for what each version
changed, so engines that pin an older commit know what they gain by updating.
