# Ecosystem

Ecosystem turns a native project's `manifest.json` into a build that can be
checked locally and in CI. The manifest declares which files belong to each
artifact, which dependencies it needs, and what consumers can install.

## Build the tools

Use CMake 3.20 or newer, a C++20 compiler, cxxopts, nlohmann_json 3.12 and
matching LLVM and Clang development packages. From the repository root, build
Marx first. It generates the developer project that builds both tools.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
./build/marx sync
./build/marx build debug
```

## Inspect a project

Run these commands from a project root with both executables on your path.

```sh
marx sync
engels check repo
engels report matrix --json
```

Marx updates the generated build files. Review the changes before committing
them. Engels checks the project and reports the configurations and artifacts
available for a build.

## Install a library

Declare the exported artifacts in `install_artifacts`. Install the configured
build with `cmake --install` and point the consumer's `CMAKE_PREFIX_PATH` at
the installed prefix. The consumer can then import the exported targets
with `find_package`.

Ecosystem-Bot runs the native checks on GitHub and publishes the documentation
built by Engels. Ecosystem-Release reads prepared distributions from Marx and
verifies the corresponding evidence.
