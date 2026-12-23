#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Reuse the Khronos loader from a local WiVRn Android build. No Gradle/network needed.
set -euo pipefail
cd "$(dirname "$0")/../.."
sdk=${ANDROID_HOME:-$HOME/Android/Sdk}
ndk=${ANDROID_NDK_HOME:-$(ls -dv "$sdk"/ndk/* | tail -1)}
bt=$(ls -dv "$sdk"/build-tools/* | tail -1)
cc="$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
glue="$ndk/sources/android/native_app_glue"
dir=tools/spacewarp_capture
out=build/spacewarp-capture
dest="$out/lib/arm64-v8a"
mkdir -p "$dest"
inc=$(find .cxx -path '*/arm64-v8a/_deps/openxr_loader-src/include/openxr/openxr.h' -print -quit)
loader=$(find build/intermediates/stripped_native_libs -path '*/arm64-v8a/libopenxr_loader.so' -print -quit)
if [[ -z $inc || -z $loader ]]; then echo "Build WiVRn for Android first." >&2; exit 1; fi
cp "$loader" "$dest/"
"$cc" -c -fPIC -O2 "$glue/android_native_app_glue.c" -o "$out/glue.o"
"$cc++" -std=c++20 -fPIC -shared -O2 -static-libstdc++ -I"$glue" -I"${inc%/openxr/openxr.h}" "$dir/probe.cpp" "$out/glue.o" -o "$dest/libprobe.so" -L"$dest" -lopenxr_loader -landroid -lEGL -lGLESv3 -llog -Wl,--no-undefined
"$bt/aapt" package -f -M "$dir/AndroidManifest.xml" -I "$sdk/platforms/android-34/android.jar" -F "$out/unsigned.apk"
(cd "$out"; "$bt/aapt" add unsigned.apk lib/arm64-v8a/*.so)
"$bt/zipalign" -f 4 "$out/unsigned.apk" "$out/aligned.apk"
"$bt/apksigner" sign --ks "$HOME/.android/debug.keystore" --ks-pass pass:android --out "$out/probe.apk" "$out/aligned.apk"
"$bt/apksigner" verify "$out/probe.apk"
