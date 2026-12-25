# Installation

Constellation is built from source. There are no ready-made binaries, and no PyPI or Maven package yet.

## Platforms

| Platform | State |
|---|---|
| Windows x64 | Supported |
| Linux x64 | Tested on every change |
| macOS ARM64 and Intel | Tested on every change |

## Get the source

```bash
git clone https://github.com/Seragonia/constellation.git
cd constellation
```

## Build

=== "Windows"

    You need Visual Studio 2022 or later with the C++ tools, and PowerShell. The first command downloads LLVM, CMake and Ninja into `tools\` and checks their SHA-256.

    ```bat
    powershell -File build\toolchain.ps1
    build.cmd release
    ```

    The shell is `out\release\src\cli\constellation.exe`.

=== "Linux"

    You need CMake 3.28 or later, Ninja, and Clang 19 or later or GCC 15 or later. On Ubuntu 24.04, [apt.llvm.org](https://apt.llvm.org) has a recent Clang.

    ```bash
    sh build.sh release
    ```

    The shell is `out/release/src/cli/constellation`. `CC` names the compiler. Without it, the newest `clang-NN` on the path is used.

=== "macOS"

    Apple's Clang does not compile Constellation. On Apple silicon, use Homebrew's LLVM:

    ```bash
    brew install cmake ninja llvm
    CC="$(brew --prefix llvm)/bin/clang" sh build.sh release
    ```

    On an Intel Mac, take `clang` from conda-forge and set `CC` to it.

    The shell is `out/release/src/cli/constellation`. macOS cannot cap the memory of a process, so the shell needs `--memory-scope engine` on every start. See [Memory](memory.md).

## Check the build

Put the directory of the shell on your `PATH`, then:

```sh
constellation --version
constellation :memory: "RETURN 1 + 1 AS two"
```

```text
constellation 0.1.0
two
2
```

## Run the tests

=== "Windows"

    ```bat
    build.cmd release test
    ```

=== "Linux and macOS"

    ```bash
    sh build.sh release test
    ```

Some tests read published test suites. `python build/inputs.py` downloads them.

## Python package

The build makes the package when it finds Python 3.11 with its headers. It is in `out/<preset>/bindings/python`. Put that directory on `PYTHONPATH`:

=== "Windows"

    ```bat
    set PYTHONPATH=%CD%\out\release\bindings\python
    python -c "import constellation; print(constellation.version())"
    ```

=== "Linux and macOS"

    ```bash
    export PYTHONPATH="$PWD/out/release/bindings/python"
    python -c "import constellation; print(constellation.version())"
    ```

## Java package

The build makes `out/<preset>/bindings/java/constellation.jar` when it finds a JDK 11 or later. The jar holds the native library of the platform it was built on. Add it to your class path.
