# Lerp Files & XDG FileChooser

Pure C++23 File Manager (`lerp-files`) and XDG Desktop Portal FileChooser v4 (`lerp-chooser`) built on [LerpKit](https://github.com/thelerp/lerpkit).

Forked from [noctalia-dev/luciole](https://github.com/noctalia-dev/luciole), retaining full upstream git history and Luciole's headless C++23 filesystem/operations engine (`src/model`, `src/fs`, `src/operations`) while replacing the frontend with native LerpKit UI.

## Dependencies
- [LerpKit](https://github.com/thelerp/lerpkit) (`find_package(LerpKit 1.0 REQUIRED)`)
- `gio-2.0`, `gio-unix-2.0`, `libarchive`, `liblzma`, `libcurl`, `libxml-2.0`, `libacl`

## Build & Install

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
  -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build -j"$(nproc)"
ctest --test-dir build --output-on-failure
cmake --install build --prefix "$HOME/.local"
```
