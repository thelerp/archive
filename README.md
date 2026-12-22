# Lerp Archive Manager

Pure C++23 Archive Manager (`lerp-archive`) supporting browsing, search, extraction, and archive creation.

## Dependencies
- [LerpKit](https://github.com/thelerp/lerpkit) (`find_package(LerpKit 1.0 REQUIRED)`)
- Extra dependencies: libarchive

## Build & Install

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_INSTALL_PREFIX="$HOME/.local" \
  -DCMAKE_PREFIX_PATH="$HOME/.local"
cmake --build build -j"$(nproc)"
cmake --install build --prefix "$HOME/.local"
```
