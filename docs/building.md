# Building from Source

## Prerequisites

Required for the native build:

- CMake **3.25+**
- Ninja
- A C++23 compiler (GCC 13+, Clang 16+, MSVC 14.52+ recommended)
- Git, for CMake `FetchContent`
- vcpkg, or equivalent system packages for:
  - protobuf
  - abseil
  - OpenSSL
  - doctest
- Network access during the first configure, to fetch:
  - nlohmann/json
  - tree-sitter
  - tree-sitter-python
  - tree-sitter-javascript
  - Asio
  - doctest

For the Python CLI and integration tests:

- Python 3.10+
- uv

## Build

Debug:

```bash
cmake -G Ninja -B build
cmake --build build
```

Release:

```bash
cmake -G Ninja -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

## Run Tests

```bash
ctest --test-dir build --output-on-failure
uv run python -m unittest discover -s tests -v
```
