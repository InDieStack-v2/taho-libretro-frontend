# Taho libretro frontend

Source of the native console player's frontend in the Taho Android app: the code that loads one libretro core, runs it,
and draws and plays it, together with the script that builds the cores it ships with.

This is the part of the app that runs in its own process (`:libretro`). The rest of the app talks to it only over Binder
IPC, through the two `.aidl` files here.

| Path | What |
|---|---|
| `modules/libretro-native/android/src/main/cpp/` | `libtaho_libretro.so`: the frontend (`frontend.cpp`) |
| `modules/libretro-native/android/src/main/java/expo/modules/libretro/` | `LibretroHostService` (the `:libretro` service), its JNI face and the log |
| `modules/libretro-native/android/src/main/aidl/` | the Binder interface to the app |
| `modules/libretro-native/android/src/main/jniLibs/SOURCE` | the exact upstream commit of every bundled core |
| `scripts/build-libretro-cores.sh` | builds the cores from those commits (the only change to upstream is adding `vfs-fd.c` to mGBA's libretro target) |

Licence: GNU General Public License 2.0 or later (`COPYING`); used under version 3 (`COPYING.GPL-3.0`) together with Mesen-S.
The cores keep their own licences (mGBA MPL-2.0, Gambatte GPL-2.0, FCEUmm GPL-2.0+, Mesen-S GPL-3.0).

Releases are tagged with the app version that shipped them.
