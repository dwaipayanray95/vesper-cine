#!/usr/bin/env bash
# Host-side tests for the platform-independent native code.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
CPP="$ROOT/android/app/src/main/cpp"
OUT="$(mktemp -d)"
g++ -std=c++20 -O1 -Wall -Wextra -I"$CPP" "$CPP/color_science.cpp" "$ROOT/test/native/color_science_test.cpp" -o "$OUT/color_test"
"$OUT/color_test"

# Type check the Android-side sources: real Vulkan headers, and minimal
# stand-ins for NDK camera/media/AAudio headers in test/native/android_stubs
# (signatures transcribed from the NDK reference). The real check is the
# Gradle NDK build.
if [ -f /usr/include/vulkan/vulkan.h ]; then
  g++ -std=c++20 -Wall -Wextra -Wno-missing-field-initializers -fsyntax-only -I"$ROOT/test/native/android_stubs" -I"$CPP" "$CPP/vulkan_engine.cpp"
  for f in camera_engine recorder native_bridge focus_controller iso_analysis sensor_calib dng_writer gyroflow imu_logger audio_meter npu_runner; do
    g++ -std=c++20 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-parameter -fsyntax-only -I"$ROOT/test/native/android_stubs" -I"$CPP" "$CPP/$f.cpp"
  done
  echo "native sources type-check against stub NDK headers"
fi

# Runs the real Vulkan engine + shaders on a host Vulkan driver
# (`apt install mesa-vulkan-drivers libvulkan-dev` provides lavapipe).
# (grep without -q: with pipefail, grep -q exiting early made ldconfig fail on
# SIGPIPE now and then, which silently skipped this whole test.)
if [ -f /usr/include/vulkan/vulkan.h ] && ldconfig -p | grep libvulkan.so >/dev/null; then
  g++ -std=c++20 -O1 -Wno-missing-field-initializers -I"$ROOT/test/native/android_stubs" -I"$CPP" \
    "$CPP/vulkan_engine.cpp" "$CPP/sensor_calib.cpp" "$CPP/npu_runner.cpp" "$ROOT/test/native/ahb_host_fake.cpp" "$ROOT/test/native/gpu_pipeline_test.cpp" -lvulkan -o "$OUT/gpu_test"
  "$OUT/gpu_test" | grep -v "^\[Vesper_Vulkan\]" || exit 1
fi

# Calibration tool (numpy only).
python3 "$ROOT/tools/calibration/test_calibration.py" | tail -1

# NPU noise model, Anscombe round-trip, and GPU chroma NR port (numpy only).
python3 "$ROOT/tools/npu/test_npu.py" | tail -1

# Focus controller (smooth pulls + exposure glide).
g++ -std=c++20 -O1 -Wall -Wextra -I"$CPP" "$CPP/focus_controller.cpp" "$ROOT/test/native/focus_controller_test.cpp" -o "$OUT/focus_test"
"$OUT/focus_test"

# ISO analysis (native ISO / HCG detection from a dark-frame sweep).
g++ -std=c++20 -O1 -Wall -Wextra -I"$CPP" "$CPP/iso_analysis.cpp" "$ROOT/test/native/iso_analysis_test.cpp" -o "$OUT/iso_test"
"$OUT/iso_test"

# Sensor calibration: burst statistics + DNG writer on a simulated sensor, then
# tools/calibration/sensor.py must find the simulated faults in its sweeps.
g++ -std=c++20 -O2 -Wall -Wextra -I"$CPP" "$CPP/sensor_calib.cpp" "$CPP/dng_writer.cpp" "$ROOT/test/native/sensor_calib_test.cpp" -o "$OUT/sensor_test"
"$OUT/sensor_test" "$OUT"
python3 "$ROOT/tools/calibration/test_sensor.py" "$OUT" | tail -1

# Gyroflow: GCSV writer, time alignment, orientation mapping, lens intrinsics.
g++ -std=c++20 -O1 -Wall -Wextra -I"$CPP" "$CPP/gyroflow.cpp" "$ROOT/test/native/gyroflow_test.cpp" -o "$OUT/gyroflow_test"
"$OUT/gyroflow_test"

# Audio level meter (pure part; the AAudio monitor is type-checked above).
g++ -std=c++20 -O1 -Wall -Wextra -DVESPER_NO_AAUDIO -I"$CPP" "$CPP/audio_meter.cpp" "$ROOT/test/native/audio_meter_test.cpp" -o "$OUT/audio_meter_test"
"$OUT/audio_meter_test"

# Every native function the Dart side looks up must be exported by the engine:
# one missing symbol makes the whole FFI binding fail and the app shows
# "NATIVE ENGINE UNAVAILABLE" with no camera (0.28.0-0.29.0: vesper_set_gyroflow_orientation).
missing=$(comm -23 \
    <(grep -o "'vesper_[a-z0-9_]*'" "$ROOT/lib/services/vesper_native.dart" | tr -d "'" | sort -u) \
    <(grep -ho 'EXPORT [^(]*\bvesper_[a-z0-9_]*(' "$CPP"/*.cpp | grep -o 'vesper_[a-z0-9_]*' | sort -u))
if [ -n "$missing" ]; then
    echo "FAIL: Dart looks up native functions the engine does not export: $missing" >&2
    exit 1
fi
echo "all Dart FFI symbols are exported"
