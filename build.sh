#!/usr/bin/env bash
set -euo pipefail

project="$(cd "$(dirname "$0")" && pwd)"
build="$project/build"
prefix="$build/prefix"
deps="${PIPEWIRE_MAC_DEPS_PREFIX:-}"

export PKG_CONFIG_LIBDIR=""
if command -v brew >/dev/null 2>&1; then
  brew_prefix="$(brew --prefix 2>/dev/null || true)"
elif [[ -d /usr/local/opt ]]; then
  brew_prefix=/usr/local
else
  brew_prefix=
fi
pkg_paths=("$build/prefix/libdata/pkgconfig")
if [[ -n "$deps" ]]; then
  pkg_paths+=("$deps/lib/pkgconfig")
fi
if [[ -n "${brew_prefix:-}" ]]; then
  pkg_paths+=("$brew_prefix/lib/pkgconfig")
fi
pkg_paths+=("/usr/local/lib/pkgconfig")
IFS=':' joined="${pkg_paths[*]}"
export PKG_CONFIG_PATH="$joined${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

for tool in clang cmake curl ninja pkg-config python3 shasum tar; do
  command -v "$tool" >/dev/null || { echo "Missing build tool: $tool" >&2; exit 1; }
done

# glib/gettext are used as prebuilt conda-forge binaries (no source build);
# only PipeWire, WirePlumber and the CoreAudio bridge are compiled here.
case "$(uname -m)" in
  arm64) mm_arch=osx-arm64 ;;
  *) mm_arch=osx-64 ;;
esac
conda_dir="${TMPDIR:-/tmp}/pwmac-conda-$(uname -m)"
if [[ ! -e "$conda_dir/lib/pkgconfig/glib-2.0.pc" ]]; then
  mkdir -p "$build/mm"
  if [[ ! -x "$build/mm/bin/micromamba" ]]; then
    curl --fail -L --show-error --retry 2 -o "$build/mm/micromamba.tar.bz2" \
      "https://micro.mamba.pm/api/micromamba/$mm_arch/latest"
    tar -xjf "$build/mm/micromamba.tar.bz2" -C "$build/mm"
  fi
  "$build/mm/bin/micromamba" create -y -p "$conda_dir" -c conda-forge glib gettext pkg-config
fi
ln -sfn "$conda_dir" "$build/conda"
# glib >= 2.90 lists zlib in gio-2.0.pc Requires.private, but conda-forge
# libzlib ships no zlib.pc (zlib.h comes from the macOS SDK). Generate a shim.
if [[ ! -e "$conda_dir/lib/pkgconfig/zlib.pc" ]]; then
  cat > "$conda_dir/lib/pkgconfig/zlib.pc" <<EOF
prefix=$conda_dir
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library (shim; conda-forge ships no zlib.pc)
Version: 1.3.2
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
fi
export PKG_CONFIG_PATH="$conda_dir/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
pkg-config --print-errors --exists glib-2.0 'gio-unix-2.0' sndfile

meson="$build/venv/bin/meson"
if [[ ! -x "$meson" ]]; then
  python3 -m venv "$build/venv"
  "$build/venv/bin/python" -m pip --disable-pip-version-check install 'meson==1.10.2'
fi

fetch() {
  local name="$1" url="$2" sha256="$3" dir="$4"
  if [[ ! -f "$build/$name.tar.gz" ]]; then
    curl --fail -L --show-error --retry 2 -o "$build/$name.tar.gz" "$url"
  fi
  echo "$sha256  $build/$name.tar.gz" | shasum -a 256 -c -
  rm -rf "$build/$dir"
  tar -xzf "$build/$name.tar.gz" -C "$build"
}

mkdir -p "$build"
fetch pipewire-1.6.12 \
  'https://codeload.github.com/PipeWire/pipewire/tar.gz/refs/tags/1.6.12' \
  73dd5d5c7e67993d33de0930df5189bd5cb8883d8e3c81ab7866b1370f029eb3 \
  pipewire-1.6.12
patch -p1 -d "$build/pipewire-1.6.12" < "$project/port/pipewire-macos.patch"

fetch wireplumber-0.5.12 \
  'https://codeload.github.com/PipeWire/wireplumber/tar.gz/refs/tags/0.5.12' \
  0ce5cd48087bc5b559d7e1a947e9e0adb2a9b6f1dabd984af801f30fbba5e19c \
  wireplumber-0.5.12
patch -p1 -d "$build/wireplumber-0.5.12" < "$project/port/wireplumber-macos.patch"

fetch epoll-shim-0.0.20240608 \
  'https://codeload.github.com/jiixyj/epoll-shim/tar.gz/refs/tags/v0.0.20240608' \
  8f5125217e4a0eeb96ab01f9dfd56c38f85ac3e8f26ef2578e538e72e87862cb \
  epoll-shim-0.0.20240608

cmake -S "$build/epoll-shim-0.0.20240608" -B "$build/epoll-build" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$build/prefix" \
  -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_TESTING=OFF >/dev/null
cmake --build "$build/epoll-build" >/dev/null
# Force a fresh copy: otherwise file(INSTALL) skips the unchanged dylib and
# epoll-shim's install script runs install_name_tool -delete_rpath on the
# already-stripped destination, printing a spurious error on every rerun.
rm -f "$build/prefix/lib/libepoll-shim-interpose.0.dylib"
cmake --install "$build/epoll-build" >/dev/null
# Homebrew pkg-config paths cannot contain unescaped spaces; quote the shim's own.
sed -i '' 's|-L${libdir}|-L"${libdir}"|; s|-I${includedir}/libepoll-shim|-I"${includedir}/libepoll-shim"|' \
  "$build/prefix/libdata/pkgconfig/epoll-shim.pc"

export CFLAGS="-include '$project/port/darwin-compat.h'"
"$meson" setup --wipe "$build/pw-build" "$build/pipewire-1.6.12" \
  --prefix="$prefix" --libdir=lib --buildtype=release --auto-features=disabled \
  -Ddbus=disabled -Dflatpak=disabled -Dpipewire-v4l2=disabled -Dpipewire-jack=disabled \
  -Dexamples=disabled -Dtests=disabled -Dvideoconvert=disabled -Dvideotestsrc=disabled \
  -Dsession-managers=[] -Dpw-cat=enabled -Dsndfile=enabled >"$build/setup.log" 2>&1
ninja -C "$build/pw-build" >"$build/compile.log" 2>&1 || { tail -100 "$build/compile.log" >&2; exit 1; }
"$meson" install -C "$build/pw-build" >/dev/null

# Ship a session-manager-only conf.d drop-in and install pw-mac's private runtime defaults.
install -d "$prefix/share/pipewire/pipewire.conf.d" "$prefix/share/wireplumber/wireplumber.conf.d"
install -m 0644 "$project/port/10-macos.conf" "$prefix/share/pipewire/pipewire.conf.d/"
install -m 0644 "$project/port/10-macos-wireplumber.conf" "$prefix/share/wireplumber/wireplumber.conf.d/"

export PKG_CONFIG_PATH="$prefix/libdata/pkgconfig:$prefix/lib/pkgconfig:$PKG_CONFIG_PATH"
export LDFLAGS="-L$conda_dir/lib"
export CFLAGS="-I$conda_dir/include"
"$meson" setup --wipe "$build/wp-build" "$build/wireplumber-0.5.12" \
  --prefix="$prefix" --libdir=lib --buildtype=release \
  -Dsystem-lua=false -Dintrospection=disabled -Ddoc=disabled -Dtests=false \
  >"$build/wp-setup.log" 2>&1 || { tail -100 "$build/wp-setup.log" >&2; exit 1; }
ninja -C "$build/wp-build" >"$build/wp-compile.log" 2>&1 || { tail -100 "$build/wp-compile.log" >&2; exit 1; }
"$meson" install -C "$build/wp-build" >/dev/null

clang -O2 -std=c11 -Wall -Wextra -Werror \
  -I"$prefix/include/pipewire-0.3" -I"$prefix/include/spa-0.2" \
  "$project/coreaudio.c" -L"$prefix/lib" -lpipewire-0.3 \
  -framework AudioToolbox -framework CoreAudio -framework CoreFoundation \
  -o "$prefix/bin/pw-coreaudio"
codesign --force --sign - "$prefix/bin/pw-coreaudio" >/dev/null 2>&1 || true

# Bundle the bridge as an app so macOS TCC attributes microphone access to
# it; the launcher script injects the runtime dir because LaunchServices
# does not inherit pw-mac's environment.
app="$prefix/PipeWireCoreAudio.app/Contents"
mkdir -p "$app/MacOS"
# cp, not mv: pw-mac start checks that $prefix/bin/pw-coreaudio exists.
cp "$prefix/bin/pw-coreaudio" "$app/MacOS/pw-coreaudio.bin"
cat > "$app/MacOS/pw-coreaudio" <<EOF
#!/bin/zsh
export PIPEWIRE_RUNTIME_DIR="\$1"
shift
export PIPEWIRE_REMOTE="pipewire-0"
export PIPEWIRE_CONFIG_DIR="$prefix/share/pipewire"
export PIPEWIRE_MODULE_DIR="$prefix/lib/pipewire-0.3"
export SPA_PLUGIN_DIR="$prefix/lib/spa-0.2"
export DYLD_FALLBACK_LIBRARY_PATH="$prefix/lib:$conda_dir/lib"
exec "\${0%/*}/pw-coreaudio.bin" "\$@"
EOF
chmod +x "$app/MacOS/pw-coreaudio"
install -m 0644 "$project/port/microphone.plist" "$prefix/PipeWireCoreAudio.app/Contents/Info.plist"
codesign --force --deep --sign - "$prefix/PipeWireCoreAudio.app" >/dev/null 2>&1 || true
chmod +x "$project/pw-mac"
echo "Built: $prefix/bin/pipewire, wireplumber, pw-coreaudio"
