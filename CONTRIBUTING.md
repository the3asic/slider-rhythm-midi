# Contributing

Thanks for helping improve Slider Rhythm MIDI. Please search existing issues before opening a new one. For a bug report, include the plug-in commit or version, OS and DAW versions, instrument/kit, exact reproduction steps, expected result, and actual result. For MIDI mapping issues, include MIDI note numbers and the active Kit Mapping preset.

## Development Workflow

1. Configure and build with tests enabled (`cmake --preset upstream && cmake --build --preset upstream --parallel`).
2. Run `ctest --preset upstream --output-on-failure` and ensure zero compiler warnings (`-Wall -Wextra` on Clang/GCC, `/W4` on MSVC).
3. Keep audio-thread work strictly bounded and allocation-free (`processBlock` / `processBlockBypassed`).
4. Do not modify or remove any of the 145 frozen v1.0 host parameter IDs documented in `docs/UPSTREAM_COMPATIBILITY_MIGRATION.md`.

By contributing, you agree that your contribution is licensed under the repository's AGPL-3.0-only license.
