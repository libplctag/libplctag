# Building and testing the MVP

The tests are listed in [docs/MVP_tests.md](../../../docs/MVP_tests.md). Build outside `build/`, and do not rebuild a tree while a suite runs from it.

## macOS toolchain

Homebrew gcc with the Command Line Tools SDK:

```sh
export SDKROOT=/Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk
```

## ASan and UBSan build (the default)

`USE_MEM_SANITIZERS` is on by default.

```sh
cmake -S . -B ../mvpbuild -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=gcc-16 -DCMAKE_CXX_COMPILER=g++-16
cmake --build ../mvpbuild -j8
```

Check the build's exit code; a failed target leaves the old binary in place.

## TSan build

TSan needs Apple clang on macOS, and cannot be combined with ASan.

```sh
cmake -S . -B ../tsanbuild -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=/usr/bin/clang -DCMAKE_CXX_COMPILER=/usr/bin/clang++ \
      -DUSE_MEM_SANITIZERS=0 -DUSE_THREAD_SANITIZERS=1
cmake --build ../tsanbuild -j8
```

## Windows

Cross-build with MinGW:

```sh
cmake -S . -B ../winbuild -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc \
      -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres
cmake --build ../winbuild -j4
```

## Lint (A34)

The brace check needs `clang-tidy`:

```sh
cmake --build ../mvpbuild --target lint
```

## Running the tests

From the build directory:

| Tests | Command |
| --- | --- |
| U (unit) | `ctest -R unit` |
| S, W, X without the 10-minute X4 | `ctest -R "unit\|mvp_" -LE long` |
| X4 alone | `ctest -R mvp_stress_X4 -V` |
| One test | `ctest -R mvp_system_S26 -V` |
| Old programs that run against the MVP | `ctest -R mvp_old_` |

`run_mvp_tests.py` starts `ab_server` with each test's flags, on free ports. Set `PYTHONPYCACHEPREFIX` to a scratch directory so no `.pyc` files land in the tree.

On Linux under ASan in a VM, set `ASAN_OPTIONS=detect_stack_use_after_return=0`.
