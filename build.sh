#!/usr/bin/env bash
set -euo pipefail
# Non-login MSYS2 shells do not initialize the system-tool path.
case ${OSTYPE:-} in msys*|cygwin*) export PATH="/usr/bin:$PATH" ;; esac
cd -- "$(dirname -- "$0")"
mkdir -p out
# A direct Windows bash invocation has no /usr/bin on PATH until this is sourced.
# Initialize before uname so it cannot fall through to the Unix build branch.
source ./msys2-env.sh
# Windows: MSYS2 CLANG64 (packages in docs/order1886-build.md). The GPU library is static
# there and CMake links order1886-runtime.exe as well; no PGO (GCC-only flags), LTO off by default.
case $(uname -s) in
MINGW*|MSYS*)
    # shellcheck source=msys2-env.sh
    source ./msys2-env.sh
    # MSYS2 bash started from another MSYS runtime (Git Bash, agent shells) drops TMP, TEMP and
    # TMPDIR, so native tools cannot make temp files: windres stops with "Unable to create temp
    # file" and pad-test's mkstemp fails. /tmp exists in every MSYS2 install.
    export TMPDIR=${TMPDIR:-/tmp} TMP=${TMP:-/tmp} TEMP=${TEMP:-/tmp}
    ninja_jobs=()
    if [[ ${ORDER1886_BUILD_JOBS+x} ]]; then
        if [[ ! $ORDER1886_BUILD_JOBS =~ ^([1-9]|[12][0-9]|3[0-2])$ ]]; then
            echo 'ORDER1886_BUILD_JOBS must be an integer from 1 to 32.' >&2; exit 1
        fi
        ninja_jobs=(-j "$ORDER1886_BUILD_JOBS")
    fi
    for tool in clang cmake ninja pkg-config; do
        command -v "$tool" >/dev/null || { echo "Need $tool from MSYS2 CLANG64 (docs/order1886-build.md)." >&2; exit 1; }
    done
    if [[ ! -f gpu/third_party/imgui/imgui.h ||
          ! -f gpu/third_party/xbyak/xbyak/xbyak.h ||
          ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt ]]; then
        git submodule update --init --recursive
    fi
    cmake -S gpu -B out/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DORDER1886_PGO=off \
        -DORDER1886_LTO="${ORDER1886_LTO:-OFF}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
    echo "GPU library and loader: LTO ${ORDER1886_LTO:-OFF}"
    if ! ninja "${ninja_jobs[@]}" -C out/gpu order1886-runtime ps4-gpu-capabilities > out/gpu-build.log 2>&1; then
        grep -v '^\[' out/gpu-build.log | tail -40 >&2
        echo 'Build failed (full log: out/gpu-build.log)' >&2; exit 1
    fi
    cp out/gpu/order1886-runtime.exe out/gpu/ps4-gpu-capabilities.exe out/
    # FSR 3.1 provider, loaded by the runtime from its own folder (vk_upscale_providers.cpp).
    cmake -S gpu/upscalers/fsr3 -B out/fsr3-provider -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
    if ! ninja "${ninja_jobs[@]}" -C out/fsr3-provider order1886_fsr3 >> out/gpu-build.log 2>&1; then
        grep -v '^\[' out/gpu-build.log | tail -40 >&2
        echo 'FSR 3.1 provider build failed (full log: out/gpu-build.log)' >&2; exit 1
    fi
    cp out/fsr3-provider/order1886_fsr3.dll out/
    if [[ ${1:-} == --test ]]; then
        tests=(runtime sema runtime-keys event-flag memory-hooks memory-read-backing memory-ownership memory-output-publication flex-span services content
               order-render-baseline htile-expand srt-descriptor-validation pad pad-map frame-trace wait-watchdog stage-trace present-diagnostics order-rt-switch
               perf-overlay order-cache-logic order-light-layout order-upscale-startup order-shader-math order-spirv addr64-readconst srt-determinism pipeline-binary-cache order-face-redraw order-reflection-coverage pipeline-binary-initialization order-compile-event order-frame-stalls order-level-recipes order-recipe-background amd-paths mouse-look order-menu-chord mp3 videodec order-process-exit order-ao-denoise order-level-identity order-level-recipes-seed order-shader-meta order-motion-blur order-gpu-select order-memory-policy order-fg-limit order-pipeline-store draw-pipe-copies order-oom-fallback order-ssbo-barrier
               trophy-history audio-downmix cpu-check isa-emulate isa-stub tsc-clock
               png-decode aliasing depth-stencil-state async-compiler warmup-inbox
               wave-stats pass-census frame-capture async-pipeline-cache
               async-fetch-snapshot readback-queue wait-diagnostics readback-sources page-state selective-readbacks htile-metadata image-rejection image-type-map upstream-fixes sampler-validity index-buffer-request stencil-surface missing-imports gnm-decisions shared-memory-barriers irq-controller)
        ninja "${ninja_jobs[@]}" -C out/gpu "${tests[@]/%/-test}"
        for test in "${tests[@]}"; do
            case $test in
                wait-watchdog)
                    python tests/check_wait_watchdog.py "out/gpu/$test-test.exe"
                    continue
                    ;;
                srt-determinism)
                    # Launch two independent processes. Different block addresses must
                    # leave every emitted SPIR-V word unchanged.
                    dir=$(mktemp -d "$PWD/out/srt-determinism.XXXXXX")
                    for layout in forward reverse; do
                        "out/gpu/$test-test.exe" "$layout" "$dir/$layout.spv"
                    done
                    python -c 'from pathlib import Path
import sys
a,b = (Path(p).read_bytes() for p in sys.argv[1:])
if not a or a != b: sys.exit("SRT determinism failed")' "$dir/forward.spv" "$dir/reverse.spv"
                    echo "SRT determinism: identical SPIR-V with reversed block addresses"
                    continue ;;
                order-compile-event)
                    "out/gpu/$test-test.exe" residual
                    args=() ;;
                order-reflection-coverage)
                    for mode in off legacy on tint; do "out/gpu/$test-test.exe" "$mode"; done
                    continue ;;
                selective-readbacks)
                    for mode in 0 1 2 3 999; do ORDER1886_READBACKS=$mode "out/gpu/$test-test.exe"; done
                    continue ;;
                flex-span)
                    # The committed size is read once per process: the default, then the low-RAM value.
                    env -u ORDER1886_FLEX_SPAN_MB "out/gpu/$test-test.exe" 1024
                    ORDER1886_FLEX_SPAN_MB=640 "out/gpu/$test-test.exe" 640
                    ORDER1886_FLEX_SPAN_MB=256 "out/gpu/$test-test.exe" 1024
                    continue ;;
                pad)
                    for mode in 0 1; do ORDER1886_PAD_SNAPSHOT=$mode "out/gpu/$test-test.exe"; done
                    continue ;;
                mp3) args=(tests/data/sine.mp3) ;;
                videodec) args=(tests/data/tiny.h264) ;;
                isa-stub) args=(tests/data/isa_fixture.bin) ;;
                frame-trace) args=("$(mktemp -d "$PWD/out/frame-trace-test.XXXXXX")/frames.csv") ;;
                stage-trace) args=("$(mktemp -d "$PWD/out/stage-trace-test.XXXXXX")/stages") ;;
                order-pipeline-store) args=("$(mktemp -d "$PWD/out/pipeline-store-test.XXXXXX")") ;;
                trophy-history) args=("$(mktemp -d "$PWD/out/trophy-history-test.XXXXXX")" lifecycle) ;;
                *) args=() ;;
            esac
            "out/gpu/$test-test.exe" "${args[@]}"
        done
        python -m unittest discover -s tests -p test_order_light_dump.py
        python -m unittest discover -s tests -p 'test_order_dlss_*.py'
        python -m unittest discover -s tests -p test_reflection_spirv_audit.py
        python -m unittest discover -s tests -p test_play_stalls_analysis.py
        python -m unittest discover -s tests -p test_level_recipe_environment.py
        python -m unittest discover -s tests -p test_level_recipe_seed.py
        python -m unittest discover -s tests -p test_gpu_fault_analysis.py
        python -m unittest discover -s tests -p test_player_enhancements.py
        python -m unittest discover -s tests -p test_order1886_motion_blur.py
        python -m unittest discover -s tests -p test_order1886_hardware_options.py
        python -m unittest discover -s tests -p test_guest_memory.py
        python -m unittest discover -s tests -p test_order1886_portable.py
        printf 'Native checks passed: %s\n' "${#tests[@]}"
    fi
    python scripts/runtime_build_identity.py out/order1886-runtime.exe --completed-build --build-shell "$BASH" -- "$@"
    echo "Built $PWD/out/order1886-runtime.exe"
    exit 0
    ;;
esac
if [[ -z ${CC:-} ]]; then
    CC=$(command -v cc || command -v gcc || true)
    if [[ -z $CC ]]; then
        for candidate in /nix/store/*-gcc-wrapper-*/bin/gcc; do
            if [[ -x $candidate ]]; then CC=$candidate; break; fi
        done
    fi
fi
if [[ -z ${CC:-} ]]; then echo 'Install GCC/Clang or set CC.' >&2; exit 1; fi
# Dependencies come from pkg-config (Vulkan loader/headers, SDL3). On NixOS the
# environment is provided by shell.nix; re-enter it automatically if needed.
if ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3 && command -v cmake >/dev/null && command -v ninja >/dev/null; }; then
    if [[ -z ${ORDER1886_IN_NIX_SHELL:-} ]] && command -v nix-shell >/dev/null; then
        exec env ORDER1886_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash build.sh $*"
    fi
    echo 'Need pkg-config with vulkan and sdl3, cmake and ninja (see shell.nix).' >&2; exit 1
fi
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3 libavcodec libavutil libswscale)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3 libavcodec libavutil libswscale)"
# GPU library (shadPS4 video core + drivers), built by CMake into out/gpu/libps4gpu.so.
# ORDER1886_PGO: generate (instrumented build that writes pgo/ while the game runs), use, off.
# Default: use the profile in pgo/ when there is one. ORDER1886_LTO=OFF disables link-time optimization.
pgo=${ORDER1886_PGO:-}
if [[ -z $pgo ]]; then
    if [[ -n $(find pgo -name '*.gcda' -print -quit 2>/dev/null) ]]; then pgo=use; else pgo=off; fi
fi
mkdir -p pgo
# Required PS4 runtime submodules.
if [[ ! -f gpu/third_party/xbyak/xbyak/xbyak.h || ! -f gpu/third_party/imgui/imgui.h ]]; then
    git submodule update --init --recursive
fi
cmake -S gpu -B out/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DORDER1886_PGO="$pgo" \
    -DORDER1886_LTO="${ORDER1886_LTO:-ON}" -DORDER1886_PGO_DIR="$PWD/pgo" >/dev/null
echo "GPU library: PGO $pgo, LTO ${ORDER1886_LTO:-ON}"
# A failed GPU build must stop here: an older libps4gpu.so would otherwise be used silently.
if ! ninja -C out/gpu ps4gpu > out/gpu-build.log 2>&1; then
    grep -v '^\[' out/gpu-build.log | tail -40 >&2
    echo 'GPU library build failed (full log: out/gpu-build.log)' >&2; exit 1
fi
# $ORIGIN/gpu: packaged copies keep the library next to the binary without patching it.
gpu=(-Lout/gpu -lps4gpu -Wl,-rpath,'$ORIGIN/gpu' -Wl,-rpath,"$PWD/out/gpu" -rdynamic)
runtime=(src/runtime*.c)
# Third-party decoders: compiled once, without this project's -Werror policy.
atrac9=(third_party/LibAtrac9/C/src/*.c)
if [[ ! -f out/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer out/libatrac9.a -name '*.c') ]]; then
    rm -rf out/atrac9 && mkdir -p out/atrac9
    for source in "${atrac9[@]}"; do "$CC" -std=c99 -O2 -g -w -c "$source" -o "out/atrac9/$(basename "${source%.c}").o"; done
    ar rcs out/libatrac9.a out/atrac9/*.o
fi
# isa_emulate runs inside guest code: no XMM/YMM.
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mgeneral-regs-only -c src/isa_emulate.c -o out/isa_emulate.o
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie "${includes[@]}" -I. -Isrc src/probe.c "${runtime[@]}" src/cpu_check.c src/vulkan_smoke.c out/isa_emulate.o src/isa_rewrite.c out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/order1886-runtime
echo "Built $PWD/out/order1886-runtime"
# GPU check for run.sh (live_resolution=auto): links only the Vulkan loader.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -Igpu/shadps4 tools/gpu_capabilities.c "${libraries[@]}" -o out/ps4-gpu-capabilities
if [[ ${1:-} == --test ]]; then
    cmake --build out/gpu --target order-upscale-startup-test order-cache-logic-test order-light-layout-test order-shader-math-test order-spirv-test pipeline-binary-cache-test amd-paths-test mouse-look-test selective-readbacks-test htile-metadata-test image-rejection-test stage-trace-test present-diagnostics-test order-face-redraw-test order-reflection-coverage-test order-compile-event-test order-level-recipes-test order-recipe-background-test order-process-exit-test order-ao-denoise-test order-shader-meta-test order-motion-blur-test
    out/gpu/order-motion-blur-test
    python3 -m unittest discover -s tests -p test_order1886_motion_blur.py
    out/gpu/order-level-recipes-test
    out/gpu/order-recipe-background-test
    out/gpu/order-compile-event-test
    python3 -m unittest discover -s tests -p test_play_stalls_analysis.py
    python3 -m unittest discover -s tests -p test_level_recipe_environment.py
    python3 -m unittest discover -s tests -p test_level_recipe_seed.py
    out/gpu/order-process-exit-test
    python3 -m unittest discover -s tests -p test_gpu_fault_analysis.py
    python3 -m unittest discover -s tests -p test_player_enhancements.py
    out/gpu/order-upscale-startup-test
    out/gpu/order-ao-denoise-test
    out/gpu/order-shader-meta-test
    for mode in off legacy on tint; do out/gpu/order-reflection-coverage-test "$mode"; done
    out/gpu/order-light-layout-test
    out/gpu/order-face-redraw-test
    python -m unittest discover -s tests -p test_order_light_dump.py
    python3 -m unittest discover -s tests -p test_reflection_spirv_audit.py
    python -m unittest discover -s tests -p 'test_order_dlss_*.py'
    out/gpu/order-shader-math-test
    out/gpu/order-spirv-test
    out/gpu/pipeline-binary-cache-test
    out/gpu/order-cache-logic-test
    out/gpu/amd-paths-test
    out/gpu/mouse-look-test
    for mode in 0 1 2 3 999; do ORDER1886_READBACKS=$mode out/gpu/selective-readbacks-test; done
    out/gpu/htile-metadata-test
    out/gpu/image-rejection-test
    out/gpu/stage-trace-test "out/stage-trace-test-$$"
    out/gpu/present-diagnostics-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad.c "${libraries[@]}" -o out/pad-test
    out/pad-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_runtime.c "${runtime[@]}" out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/runtime-test
    out/runtime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc tests/test_file_mods.c -o out/file-mods-test
    out/file-mods-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_memory_read_backing.c -o out/memory-read-backing-test
    out/memory-read-backing-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_memory_ownership.c -o out/memory-ownership-test
    out/memory-ownership-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_memory_output_publication.c -o out/memory-output-publication-test
    out/memory-output-publication-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_sema.c "${runtime[@]}" out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/sema-test
    out/sema-test
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o out/content-test
    out/content-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_mp3.c src/runtime_mp3.c out/libatrac9.a -lm "${libraries[@]}" -o out/mp3-test
    out/mp3-test tests/data/sine.mp3
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_videodec.c "${libraries[@]}" -o out/videodec-test
    out/videodec-test tests/data/tiny.h264
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_services.c src/runtime_trophies.c -o out/services-test
    out/services-test
    python3 -m unittest discover -s tests -p test_order1886_trophies.py
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -mmovbe -I. -Isrc tests/test_isa_emulate.c out/isa_emulate.o -o out/isa-emulate-test
    out/isa-emulate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -c src/isa_rewrite.c -I. -Isrc -o out/isa_rewrite.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -I. -Isrc tests/test_isa_stub.c out/isa_rewrite.o out/isa_emulate.o -o out/isa-stub-test
    out/isa-stub-test tests/data/isa_fixture.bin
fi
python3 scripts/runtime_build_identity.py out/order1886-runtime --completed-build --build-shell "$BASH" -- "$@"
