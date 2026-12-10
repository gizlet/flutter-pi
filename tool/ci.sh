#!/usr/bin/env bash
set -euo pipefail

test "$(uname -m)" = aarch64
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

sudo apt-get update -q
sudo apt-get install -yq --no-install-recommends \
  build-essential ca-certificates cmake curl ninja-build pkg-config \
  libdrm-dev libgbm-dev libsystemd-dev libinput-dev libxkbcommon-dev \
  libudev-dev libegl-dev libgles-dev \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-base

git submodule update --init --depth 1 third_party/Unity

build_dir=$(mktemp -d)
trap 'rm -rf "$build_dir"' EXIT

cmake -S "$root" -B "$build_dir" -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_SESSION_SWITCHING=OFF \
  -DENABLE_VULKAN=OFF \
  -DBUILD_GSTREAMER_AUDIO_PLAYER_PLUGIN=ON \
  -DTRY_BUILD_GSTREAMER_AUDIO_PLAYER_PLUGIN=OFF \
  -DBUILD_GSTREAMER_VIDEO_PLAYER_PLUGIN=ON \
  -DTRY_BUILD_GSTREAMER_VIDEO_PLAYER_PLUGIN=OFF \
  -DLTO=ON \
  -DENABLE_TESTS=ON

cmake --build "$build_dir"
ctest --test-dir "$build_dir" --output-on-failure

"$build_dir/flutter-pi" --help > "$build_dir/help.txt" || true
grep -q 'Run the app in release mode' "$build_dir/help.txt"
grep -q -- '--logical-size' "$build_dir/help.txt"
ldd "$build_dir/flutter-pi" | tee "$build_dir/ldd.txt"
if grep -q 'not found' "$build_dir/ldd.txt"; then exit 1; fi
strings "$build_dir/flutter-pi" > "$build_dir/strings.txt"
grep -Fxq 'flutter-pi/gstreamerVideoPlayer' "$build_dir/strings.txt"
grep -Fxq 'xyz.luan/audioplayers' "$build_dir/strings.txt"
grep -Fxq 'gizlet/media' "$build_dir/strings.txt"
grep -Fxq 'gizlet/media/events' "$build_dir/strings.txt"
