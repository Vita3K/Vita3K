# Build Vita3K

Vita3K uses CMake for its project configuration and generation. In theory, it should be compatible with any project generator supported by CMake, C++20 compatible compiler and an IDE with CMake support. 

The project provides [CMake presets](https://cmake.org/cmake/help/latest/manual/cmake-presets.7.html) to allow configuring and building Vita3K without having to deal with adding the needed arguments through a command-line interface or using the user interface of your IDE. As long as your IDE or code editor supports CMake, the software should immediately detect the presets and let you choose which configuration settings you want to use to generate the program. Reference on how to use CMake presets with various IDEs and code editors can be found here:

- [Visual Studio](https://docs.microsoft.com/en-us/cpp/build/cmake-presets-vs)
- [Visual Studio Code](https://github.com/microsoft/vscode-cmake-tools/blob/main/docs/cmake-presets.md)
- [CLion](https://www.jetbrains.com/help/clion/cmake-presets.html): CMake presets in CLion are imported as CLion's [CMake profiles](https://www.jetbrains.com/help/clion/cmake-profile.html).

All presets are named after `<target_os>-<project_generator>-<compiler>`, are automatically hidden and shown depending on your host OS and generate a binary folder of path `<source_directory>/build/<preset_name>`. For command-line users, run `cmake --list-presets` on the top directory of the repository to see which presets are available to you. For presets without `<project_generator>` and/or `<compiler>`, the project generator and/or the compiler haven't been explicitly specified in the preset to let CMake fallback to the platform defaults.

If you still want to use presets but none of them works for your setup, you can make new ones by creating a `CMakeUserPresets.json` file and you can check the specification [here](https://cmake.org/cmake/help/latest/manual/cmake-presets.7.html). Git will ignore this file.

**Note: Vita3K doesn't support compilation for 32-bit/x86/i386 platforms.**

For convenience, the following building instructions are given as examples:

## Windows

### Visual Studio 2022
- Install Visual Studio 2022 and choose to install `Desktop development with C++`. You will get compiler and `cmake` required for building.

  Example for Visual Studio 2019:

  ![Required tools for VS 2022](https://i.imgur.com/bkY15Oh.png)

- Install `git` to `clone` the project. Download and install `git` from [here](https://git-scm.com).

- Install [Qt](https://www.qt.io/download) (6.11.2 or later), and select the `MSVC 2022 64-bit` component during installation.

- Clone this repo.

  ```cmd
  git clone --recursive https://github.com/Vita3K/Vita3K
  cd Vita3K
  ```

- Run Visual Studio 2022. On the project selection window open the local clone of the repository as a folder. Thanks to the integration between Visual Studio and CMake, Visual Studio will automatically detect the repository as a CMake project.
- Wait for all components for Visual Studio to be loaded. At the top of the window, there should be three new menus that allow you to select the target (specific to Visual Studio), a CMake configure preset and a CMake build preset (if available). Recommended preset for Visual Studio 2022 is *Windows with Visual Studio 2022*.

From there, the project will be ready to build right from the Visual Studio UI.

If you aren't satisfied with the way the Visual Studio integrates CMake projects and you would like to just use regular Visual Studio solution files (`.sln`), you can close Visual Studio and then open the solution file found in `build/<preset_name>/`.


### Build using terminal
-  Install:
   -  [Git](https://git-scm.com)
   -  [CMake](https://cmake.org/download/)
   -  Either the [Build Tools for Visual Studio 2022](https://aka.ms/vs/17/release/vs_BuildTools.exe) or Visual Studio 2022 with the ` Desktop development with C++` workload.
- On the Start Menu, open the `x64 Native Tools Command Prompt for Visual Studio 2022`.
  <p align="center">
    <img src="./_building/vs-cmd-prompt.png">
  </p>

- Clone the repository:
  ```cmd
  git clone --recursive https://github.com/Vita3K/Vita3K
  cd Vita3K
  ```

- Generate the project:
  ```cmd
  set Qt6_ROOT=C:\Qt\6.11.2\msvc2022_64
  cmake --preset windows-vs2022
  ```
  The line above will generate a Visual Studio 2022 project inside a folder called `build/windows-vs2022`.

- Build the project:
  ```cmd
  cmake --build build/windows-vs2022
  ```

### Experimental Npcap ARP backend

The PS Vita OS Shell on Windows uses an internal DHCP exchange for automatic
IPv4 setup. It shares the selected Windows adapter's address and uses host
sockets for application traffic. This is not a bridged network: the Shell has
no separate LAN lease, and its DHCP and address probes do not require Npcap.

The Windows ARP backend loads the [Npcap runtime](https://npcap.com/#download)
when other ARP sockets are requested. The runtime and driver must be installed
separately on the machine running Vita3K; they are not bundled with the emulator.
Building Vita3K does not require the Npcap SDK or a special CMake option.

This backend opens the selected host adapter and can send ARP frames on the
physical network. It is experimental and does not provide an isolated guest
network. Installing Npcap is not required for the Shell's DHCP path.

## macOS (Xcode)

- Install Xcode at App Store.

- Install [`brew`](https://brew.sh).

- Install dependencies with `brew`.

  ```sh
  brew install git cmake molten-vk openssl qt
  ```

  Ensure `brew` provides Qt 6.11.2 or newer. If it does not, install the official Qt 6.11.2 package and set `Qt6_ROOT` before configuring.

- Clone this repo.

  ```sh
  git clone --recursive https://github.com/Vita3K/Vita3K
  cd Vita3K
  ```

- Generate Xcode project.

  ```
  cmake --preset macos-xcode
  ```
  This example will generate a Xcode project inside a folder called `build/macos-xcode`.

- Open Xcode project `vita3k.xcodeproj` generated in `build/macos-xcode` directory.

- When prompted to create schemes, create one for the `vita3k` target only. The project builds many targets, so it will make your life easier if you create schemes as needed.

- Build the project using the Xcode UI. If needed, the build process can be invoked as well the same way as with the other platforms using a terminal:
  ```sh
  cmake --build build/macos-xcode
  ```

## Linux

- Install dependencies.

### Ubuntu/Debian

  ```sh
  sudo apt install git cmake ninja-build libsdl2-dev pkg-config libgtk-3-dev clang lld xdg-desktop-portal openssl libssl-dev qt6-base-dev
  ```

### Fedora

  ```sh
  sudo dnf install git cmake ninja-build SDL2-devel pkg-config gtk3-devel clang lld xdg-desktop-portal openssl openssl-devel libstdc++-static qt6-qtbase-devel
  ```

### Arch Linux

  ```sh
  sudo pacman -Syu --needed dbus python qt6-base qt6-multimedia qt6-svg qt6-tools sdl3 boost boost-libs clang cmake git lld ninja pkgconf openssl which
  ```

Note: Your Qt packages must provide Qt 6.11.2 or newer. If your distro ships an older Qt, install the official Qt 6.11.2 package and set `Qt6_ROOT` before running CMake.

Note: The CMake preset `linux-ninja-clang` makes use of the LLD linker, which will need to be installed in your system along with Clang.

- Clone this repo.

  ```sh
  git clone --recursive https://github.com/Vita3K/Vita3K
  cd Vita3K
  ```

- Generate the project.

  ```sh
  cmake --preset linux-ninja-clang
  ```
  This example will generate a Ninja Multi-Config (`ninja-build`) project instead of a Make (`make`, the default project generator for Linux) one inside the folder `build/linux-ninja-clang`.

- Build the project:
  ```sh
  cmake --build build/linux-ninja-clang
  ```

## Android

- Building the Android version requires both the [Android SDK](https://developer.android.com/ndk/downloads) and [Android NDK](https://developer.android.com/ndk/downloads), both can be installed from Android Studio. You will need to set the environment variable ANDROID_NDK_HOME (and ANDROID_SDK_HOME when not using Android Studio) to their proper location.

- The Android version of Vita3K relies on [vcpkg](https://vcpkg.io/en/) to build some of its dependencies.
  ```sh
  vcpkg install --triplet arm64-android
  vcpkg install --triplet x64-android
  ```
  Run these commands from the repository root so `vcpkg` can consume the repository's `vcpkg.json` manifest. You will also need to set the environment variable `VCPKG_ROOT` to its proper location.

- Building can be done with Android studio: select the Vita3K Android folder and click on the build icon or by command line:
  ```sh
  ./gradlew --stacktrace assembleReldebug
  ```

## Note

- After cloning or checking out a branch, you should always update submodules.
  ```sh
  git submodule update --init --recursive
  ```

- Only header-only Boost libraries are used, so Boost does not need to be built. By default, a system Boost is used when found, otherwise the one included with the repository.

  If needed, CMake options `VITA3K_FORCE_CUSTOM_BOOST` and `VITA3K_FORCE_SYSTEM_BOOST` can be set to change the way the CMake project looks for Boost.
