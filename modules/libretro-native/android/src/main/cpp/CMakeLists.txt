cmake_minimum_required(VERSION 3.22)
project(taho_libretro CXX)

# GPL-2.0-or-later, see frontend.cpp. One shared library: the frontend that loads a libretro core and runs it.
add_library(taho_libretro SHARED frontend.cpp)
target_compile_features(taho_libretro PRIVATE cxx_std_17)
target_compile_options(taho_libretro PRIVATE -Wall -Wextra -Wno-unused-parameter)
# The app's minSdk is below 26 (AAudio), but this library is only ever loaded in the :libretro process on Android 11+
# (LibretroNativeModule.isAvailable), so newer symbols may be weak.
target_compile_definitions(taho_libretro PRIVATE __ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__)
target_link_libraries(taho_libretro EGL GLESv2 aaudio android log dl)
# 16 KB ELF alignment for devices with 16 KB pages (Android 15+).
target_link_options(taho_libretro PRIVATE -Wl,-z,max-page-size=16384)
