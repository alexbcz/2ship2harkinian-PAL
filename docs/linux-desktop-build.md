# Linux desktop build

This project can be built on Ubuntu 22.04 / WSL with newer local dependencies installed in `/usr/local`.

## Required packages

```bash
sudo apt update
sudo apt install -y \
  build-essential git ninja-build pkg-config \
  libsdl2-net-dev \
  libpng-dev libzip-dev zlib1g-dev libbz2-dev \
  nlohmann-json3-dev libspdlog-dev libboost-dev libopengl-dev \
  python3 python3-pip zenity strace gdb
````

## CMake

Ubuntu 22.04 ships CMake 3.22, but libultraship requires CMake 3.24+.

```bash
python3 -m pip install --user cmake
hash -r
cmake --version
```

## SDL2

Ubuntu 22.04 ships SDL2 2.0.20, which is too old for this codebase.

Build and install SDL2 into `/usr/local`:

```bash
cd ~/code
git clone https://github.com/libsdl-org/SDL.git SDL2
cd SDL2
git checkout SDL2

cmake -S . -B build -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DSDL_SHARED=ON \
  -DSDL_STATIC=OFF \
  -DCMAKE_INSTALL_PREFIX=/usr/local

cmake --build build
sudo cmake --install build
sudo ldconfig

hash -r
sdl2-config --version
pkg-config --modversion sdl2
```

Expected version: newer than 2.0.20.

## tinyxml2

If CMake cannot find `tinyxml2Config.cmake`, install tinyxml2 into `/usr/local`:

```bash
cd ~/code
git clone https://github.com/leethomason/tinyxml2.git
cd tinyxml2

cmake -S . -B build -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=OFF \
  -DCMAKE_INSTALL_PREFIX=/usr/local

cmake --build build
sudo cmake --install build
```

## Build

From the repository root:

```bash
git submodule update --init --recursive
./scripts/build-linux-desktop.sh
```

## Run

Launch from the repository root so `mm.o2r` is found:

```bash
./build-cmake/mm/2s2h.elf
```

If `mm.o2r` is missing, the program will ask to generate it from a supported ROM.

## Generated files

Do not commit generated files:

```text
build-cmake/
mm.o2r
2ship.o2r
*.z64
*.n64
*.v64
```