# Ecosystem

Ecosystem models native projects in `manifest.json`. Marx resolves artifact
ownership and dependencies, generates CMake, builds targets and prepares
distributions. Engels validates the repository, reports the resolved build
matrix and checks build and release evidence.

## Bootstrap

Use CMake 3.20 or newer, a C++20 compiler, nlohmann_json 3.12, cxxopts and
matching LLVM and Clang development packages with libclang. CI uses Clang 23.
If multiple installations are present, set `LLVM_DIR` and `Clang_DIR` to
the corresponding CMake package directories.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 2
./build/marx sync
./build/marx build debug
```

The root CMake project builds the public Marx target. Run `marx sync` after
editing the manifest and review changes to tracked build files. The generated
developer project in `.ecosystem/source` also provides Engels and the tests.

## Test and install both tools

Use Linux with Git, Python 3, Node.js 20 or newer, Ninja, GNU build utilities,
clang-format, clang-tidy and the development packages for Qt 6, OpenSSL,
GoogleTest, Google Benchmark and OpenCV. The CI package list lives in
`ecosystem.github.vars.json`.

```sh
d=.ecosystem/build/project/desktop/debug/default
cmake -S .ecosystem/source -B "$d" -DECOSYSTEM_PROJECT_ROOT="$PWD" -DECOSYSTEM_BUILD_TESTS=ON
cmake --build "$d" --parallel 2
ctest --test-dir "$d" --output-on-failure --no-tests=error
cmake --install "$d" --prefix "$PWD/.ecosystem/prefix"
.ecosystem/prefix/bin/engels check repo
.ecosystem/prefix/bin/engels report matrix --json
```

Keep `bin` and `share/ecosystem/templates` together when moving a prefix.
Library providers can export CMake packages through the manifest's
`install_artifacts`. Supply the installed prefix in `CMAKE_PREFIX_PATH` to
consume those targets with `find_package`.

## Integration

[Ecosystem-Bot](https://github.com/ninecosystem/ecosystem-bot) maintains the
GitHub actions, workflow templates and their regression fixtures. Its deploy
tool checks the generated copies shipped with Ecosystem. The workflow in
`.github/workflows` calls a pinned Bot revision.

`marx prerelease` prints the attempt summary and the path to the prepared
input. [Ecosystem-Release](https://github.com/ninecosystem/ecosystem-release)
consumes this input for planning, verification and local packaging. Preparation
alone grants no publication authority.
