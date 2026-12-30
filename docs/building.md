# Building
Sunshine binaries are built using [CMake](https://cmake.org) and requires `cmake` > 3.25.

## Building Locally

### Compiler
It is recommended to use one of the following compilers:

| Compiler    | Version |
|:------------|:--------|
| GCC         | 14+     |
| Clang       | 17+     |
| Apple Clang | 15+     |

### Dependencies

CMake fetches pinned source dependencies through CPM on the first configure. Initialize the remaining Git submodules
with `git submodule update --init --recursive` before configuring.

Boost `1.89.0` or newer can be supplied as a system package. When a compatible system package is unavailable, CMake
downloads the project-locked Boost release through CPM. Static Boost libraries are preferred on every platform by
default; pass `-DBOOST_USE_STATIC=OFF` to use shared system libraries instead.

Sunshine's build and packaging automation uses packaged static Boost libraries on Arch Linux, Fedora 44 or newer,
Ubuntu 26.04 or newer, macOS with Homebrew, Windows with MSYS2, and FreeBSD. Older supported distributions continue
to use the CPM fallback because their repositories do not meet the minimum Boost version.

On Linux and FreeBSD, Sunshine and the prebuilt FFmpeg libraries use the system's shared libva core and backends.
These components share a private display-context ABI and must come from the same libva build. Sunshine also uses
the system libva headers so its compatibility shims match the installed API. Bundled libva archives and headers
are excluded from the build. The system provides libdrm, the GPU's VA-API driver, and libva's driver configuration.
AppImages use the same system libraries at runtime; they do not bundle libva.

#### Update defaults for packages

Publishers can pass the following CMake cache settings. These defaults apply when the user has no override.
The same Web UI assets work with every package.

| CMake setting                                      | Purpose                                                                           |
|:---------------------------------------------------|:----------------------------------------------------------------------------------|
| <code>SUNSHINE_DEFAULT_UPDATE_SOURCE</code>        | Select a preset from the configuration guide. Defaults to <code>github</code>.    |
| <code>SUNSHINE_CLOUDSMITH_TARGET</code>            | Cloudsmith build target, for example <code>ubuntu/noble/amd64</code>.             |
| <code>SUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND</code> | Supply the local version probe required by the <code>custom</code> source.        |
| <code>SUNSHINE_DEFAULT_UPDATE_COMMAND</code>       | Supply a command to upgrade this package. It applies only to the matching source. |

The `cloudsmith` source requires the distribution, release and architecture slugs used in the repository.
For example, use `alpine/v3.24/aarch64` for Alpine 3.24 on ARM64.

A package with a custom local helper can use these options.

```sh
cmake -S . -B build \
  -DSUNSHINE_DEFAULT_UPDATE_SOURCE=custom \
  "-DSUNSHINE_DEFAULT_UPDATE_CHECK_COMMAND=/usr/bin/package-helper latest sunshine" \
  "-DSUNSHINE_DEFAULT_UPDATE_COMMAND=/usr/bin/package-helper upgrade sunshine"
```

The probe must print one version and exit successfully within ten seconds. Use single-line commands
without credentials. The binary and authenticated configuration API expose both defaults.
Background checks and the upgrade action are independently disabled until the user enables them.

#### Prebuilt Web UI

Sunshine releases publish the platform-independent Web UI as the `@lizardbyte/sunshine` package to npm and GitHub
Packages. The package contains the production assets under `build/assets/web`, so downstream packagers can install the
Web UI without running Node.js or Vite during the native Sunshine build.

#### FreeBSD
> [!CAUTION]
> Sunshine support for FreeBSD is experimental and may be incomplete or not work as expected

##### Install dependencies
```sh
pkg install -y \
  audio/opus \
  audio/pulseaudio \
  devel/cmake \
  devel/doxygen \
  devel/evdev-proto \
  devel/git \
  devel/libevdev \
  devel/llvm19 \
  devel/ninja \
  devel/pkgconf \
  devel/qt6-base \
  ftp/curl \
  graphics/graphviz \
  graphics/libdrm \
  graphics/qt6-svg \
  graphics/wayland \
  multimedia/libva \
  net/miniupnpc \
  ports-mgmt/pkg \
  security/openssl \
  shells/bash \
  www/npm-node22 \
  x11/libX11 \
  x11/libxcb \
  x11/libXfixes \
  x11/libXrandr \
  x11/libXtst
```

Use LLVM 19 when configuring a local FreeBSD build:

```sh
export CC=clang19
export CXX=clang++19
```

#### Linux
Dependencies vary depending on the distribution. You can reference our
[linux_build.sh](https://github.com/SunshineStream/Sunshine/blob/master/scripts/linux_build.sh) script for a list of
dependencies we use in Debian-based, Fedora-based and Arch-based distributions. Please submit a PR if you would like to extend the
script to support other distributions.

Linux builds with GCC 15 or newer use shared `libstdc++` and `libgcc_s`. If you supply custom linker flags, avoid
`-static-libgcc` with shared `libstdc++`. Mixing the two exception unwinders can cause Sunshine to abort before
it can report a startup error such as a port already in use.

##### KMS Capture
If you are using KMS, patching the Sunshine binary with `setcap` is required. Some post-install scripts handle this. If building
from source and using the binary directly, this will also work:

```bash
sudo cp build/sunshine /tmp
sudo setcap cap_sys_admin,cap_sys_nice+p /tmp/sunshine
sudo getcap /tmp/sunshine
sudo mv /tmp/sunshine build/sunshine
```

##### CUDA Toolkit
When building Sunshine for a system with an NVIDIA GPU, install the CUDA Toolkit before configuring or compiling
Sunshine. CUDA support is selected at compile time and is used for NVFBC capture and direct GPU-memory NVENC encoding.
This applies to every source build, including builds made through the AUR or for third-party repositories such as
Omarchy. Installing the CUDA Toolkit after Sunshine was compiled does not enable CUDA support; Sunshine must be rebuilt.

> [!NOTE]
> Users installing a prebuilt package supplied by LizardByte do not need to install the CUDA Toolkit. This includes the
> Arch Linux package from LizardByte's [pacman-repo](https://github.com/LizardByte/pacman-repo), which is already built
> with CUDA support.

There are two caveats to CUDA:

1. The version installed depends on the version of GCC.
2. The version of CUDA you use will determine compatibility with various GPU generations.
   At the time of writing, the recommended version to use is CUDA ~13.1.
   See [CUDA compatibility](https://docs.nvidia.com/deploy/cuda-compatibility/index.html) for more info.

> [!NOTE]
> To install older versions, select the appropriate run file based on your desired CUDA version and architecture
> according to [CUDA Toolkit Archive](https://developer.nvidia.com/cuda-toolkit-archive)

#### macOS
You can either use [Homebrew](https://brew.sh) or [MacPorts](https://www.macports.org) to install dependencies.

##### Homebrew
```bash
dependencies=(
  "boost"  # Optional
  "cmake"
  "doxygen"  # Optional, for docs
  "graphviz"  # Optional, for docs
  "miniupnpc"
  "ninja"
  "node"
  "openssl@3"
  "opus"
  "pkg-config"
  "qtbase"
  "qtsvg"
)
brew install "${dependencies[@]}"
```

If there are issues with an SSL header that is not found:

@tabs_grouped{mac-architecture|:|
  @tab{ Intel |:| ```bash
    ln -s /usr/local/opt/openssl/include/openssl /usr/local/include/openssl
    ```}
  @tab{ Apple Silicon |:| ```bash
    ln -s /opt/homebrew/opt/openssl/include/openssl /opt/homebrew/include/openssl
    ```
  }
}

##### MacPorts
```bash
dependencies=(
  "cmake"
  "curl"
  "doxygen"  # Optional, for docs
  "graphviz"  # Optional, for docs
  "libopus"
  "miniupnpc"
  "ninja"
  "npm9"
  "pkgconfig"
  "qt6-qtbase"
  "qt6-qtsvg"
)
sudo port install "${dependencies[@]}"
```

#### Windows

> [!WARNING]
> Cross-compilation is not supported on Windows. You must build on the target architecture.

First, you need to install [MSYS2](https://www.msys2.org).

For AMD64 startup "MSYS2 UCRT64" (or for ARM64 startup "MSYS2 CLANGARM64") then execute the following commands.

##### Update all packages
```bash
pacman -Syu
```

##### Set toolchain variable
For UCRT64:
```bash
export TOOLCHAIN="ucrt-x86_64"
```

For CLANGARM64:
```bash
export TOOLCHAIN="clang-aarch64"
```

##### Install dependencies
```bash
dependencies=(
  "git"
  "mingw-w64-${TOOLCHAIN}-boost"  # Optional
  "mingw-w64-${TOOLCHAIN}-cmake"
  "mingw-w64-${TOOLCHAIN}-cppwinrt"
  "mingw-w64-${TOOLCHAIN}-curl-winssl"
  "mingw-w64-${TOOLCHAIN}-doxygen"  # Optional, for docs
  "mingw-w64-${TOOLCHAIN}-graphviz"  # Optional, for docs
  "mingw-w64-${TOOLCHAIN}-miniupnpc"
  "mingw-w64-${TOOLCHAIN}-openssl"
  "mingw-w64-${TOOLCHAIN}-opus"
  "mingw-w64-${TOOLCHAIN}-toolchain"
  "mingw-w64-${TOOLCHAIN}-qt6-static"
)
if [[ "${MSYSTEM}" == "UCRT64" ]]; then
  dependencies+=(
    "mingw-w64-${TOOLCHAIN}-libatomic"
    "mingw-w64-${TOOLCHAIN}-MinHook"
  )
fi
pacman -S "${dependencies[@]}"
```

Sunshine's Windows FFmpeg packages include the static Intel Video Processing Library (`libvpl`) for Quick Sync.
If you supply a custom FFmpeg build that requires an external copy, install `mingw-w64-${TOOLCHAIN}-libvpl`.

Static Qt is enabled by default on Windows. Sunshine automatically adds the MSYS2 static Qt prefix at
`${MINGW_PREFIX}/qt6-static` when that package is installed. If an IDE does not inherit `MINGW_PREFIX`, Sunshine
derives the same prefix from the selected compiler. If static Qt is installed in a custom location, specify it with
`-DCMAKE_PREFIX_PATH=/path/to/qt6-static`.

To use dynamic Qt instead, configure with `-DSUNSHINE_USE_STATIC_QT=OFF` and ensure the dynamic Qt package is
available through the normal toolchain prefix.

To create a WiX installer, you also need to install [.NET](https://dotnet.microsoft.com/download).

To build the frontend, install native [Node.js](https://nodejs.org/en/download) for the target architecture. The
MSYS2 Node.js package is not supported because its shared runtime cannot load the native binding required by Rolldown.

### Clone
Install [Git](https://git-scm.com) and clone the default branch with its submodules.

```bash
git clone --single-branch --recurse-submodules https://github.com/SunshineStream/Sunshine.git sunshine
cd sunshine
mkdir build
```

`--single-branch` keeps the full history of `master` for `git bisect` and skips unrelated branches, including
the large `screenshots` branch used for CI comparisons. Future fetches track only `master` by default.
Omit `--single-branch` if you need to track all branches.

If your existing clone tracks all branches, run this command once inside it to skip only `screenshots`
on future fetches from `origin`.

```bash
git config --local --add remote.origin.fetch "^refs/heads/screenshots"
```

This leaves previously downloaded objects and the existing `origin/screenshots` reference in place.
To omit that branch from the history view, use `git log --exclude=refs/remotes/origin/screenshots --all`.

### Build

```bash
cmake -B build -G Ninja -S .
cmake --build build
```

> [!TIP]
> Available build options can be found in
> [options.cmake](https://github.com/SunshineStream/Sunshine/blob/master/cmake/prep/options.cmake).

### Package

@tabs_grouped{platform|:|
  @tab{FreeBSD |:| @tabs{
    @tab{pkg |:| ```bash
      cpack -G FREEBSD --config ./build/CPackConfig.cmake
      ```}
  }}
  @tab{Linux |:| @tabs{
    @tab{deb |:| ```bash
      cpack -G DEB --config ./build/CPackConfig.cmake
      ```}
    @tab{rpm |:| ```bash
      cpack -G RPM --config ./build/CPackConfig.cmake
      ```}
  }}
  @tab{macOS |:| @tabs{
    @tab{DragNDrop |:| ```bash
      cpack -G DragNDrop --config ./build/CPackConfig.cmake
      ```}
  }}
  @tab{Windows |:| @tabs{
    @tab{WiX MSI |:| ```bash
      cpack -G WIX --config ./build/CPackConfig.cmake
      ```}
    @tab{Portable |:| ```bash
      cpack -G ZIP --config ./build/CPackConfig.cmake
      ```}
  }}
}

#### Unified Windows installer

Build the WiX MSI separately on AMD64 and ARM64 from the same revision and version. The
[Windows workflow](https://github.com/SunshineStream/Sunshine/blob/master/.github/workflows/ci-windows.yml)
combines both packages into one offline executable with WiX Burn. For a local unsigned build, place the two MSIs
in `packages/` at the repository root as `Sunshine-Windows-AMD64-installer.msi` and
`Sunshine-Windows-ARM64-installer.msi`.

Install the Visual Studio C++ build tools with x86 support. The commands below use Visual Studio 2026
and require CMake 4.2 or later. For Visual Studio 2022, use `-G "Visual Studio 17 2022"` instead.
Keep `-A Win32` because WiX Burn loads the x86 extension on both architectures.
Run the following in PowerShell from the AMD64 checkout.

```powershell
cmake -G "Visual Studio 18 2026" -A Win32 -S tools/windows-installer -B cmake-build-setup
cmake --build cmake-build-setup --config Release
dotnet tool install --tool-path build/burn wix --version 4.0.6
./build/burn/wix.exe extension add WixToolset.Bal.wixext/4.0.6
./build/burn/wix.exe build -arch x86 -ext WixToolset.Bal.wixext `
  -b cmake-build-setup/Release build/wix_packaging/sunshine-bundle.wxs -o build/Sunshine-Windows-installer.exe
```

The x86 WiX standard bootstrapper selects the native MSI and displays its setup screens during interactive
installation. Its SunshineSetup extension allows switching between release and PR builds. A second independent
setup exits with Windows Installer error 1618 while the first is running.

### Remote Build
It may be beneficial to build remotely in some cases. This will enable easier building on different operating systems.

1. Fork the project
2. Activate workflows
3. Trigger the *CI* workflow manually
4. Download the artifacts/binaries from the workflow run summary
