#!/usr/bin/env bash
# ==============================================================================
# RK3588 M10 AF - Cross-compilation build script
#
# Resolves the Buildroot toolchain without hard-coded user paths:
#   1. --toolchain <file|dir>
#   2. TOOLCHAIN_FILE / CMAKE_TOOLCHAIN_FILE / M10_TOOLCHAIN_FILE
#   3. LIXIN_UTILS_DIR (or LIXIN_CXX_UTILS_DIR) + buildroot_rk3588.toolchain.cmake
#   4. <repo>/../lixin_cxx_utils/...
#   5. Common system/developer directories
# ==============================================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
PROJECT_DIR="$(cd "${SCRIPT_DIR}/.." && pwd -P)"

TOOLCHAIN_NAME="buildroot_rk3588.toolchain.cmake"
BUILD_DIR="${BUILD_DIR:-${PROJECT_DIR}/build}"
BUILD_TYPE="${BUILD_TYPE:-Release}"
GENERATOR="${CMAKE_GENERATOR:-Ninja}"
JOBS=""
TOOLCHAIN_ARG=""
CLEAN=false
VERBOSE=false

usage() {
    cat <<EOF
Usage: $(basename "$0") [options]

Options:
  -t, --toolchain <file|dir>  Toolchain file, or a directory containing
                              ${TOOLCHAIN_NAME}
  -d, --build-dir <dir>       Build directory (default: <repo>/build)
  -b, --build-type <type>     CMake build type (default: Release)
  -j, --jobs <n>              Parallel build jobs (default: generator default)
      --clean                 Remove the build directory before configuring
  -v, --verbose               Verbose build commands
  -h, --help                  Show this help

Environment:
  TOOLCHAIN_FILE              Toolchain file path (highest-priority env var)
  CMAKE_TOOLCHAIN_FILE        Alias for TOOLCHAIN_FILE
  M10_TOOLCHAIN_FILE          Alias for TOOLCHAIN_FILE
  LIXIN_UTILS_DIR             Directory containing ${TOOLCHAIN_NAME}
  LIXIN_CXX_UTILS_DIR         Alias for LIXIN_UTILS_DIR
  BUILD_DIR, BUILD_TYPE       Defaults for --build-dir / --build-type
  CMAKE_GENERATOR             CMake generator (default: Ninja)

Examples:
  ./scripts/build.sh
  LIXIN_UTILS_DIR=/opt/lixin_cxx_utils ./scripts/build.sh
  TOOLCHAIN_FILE=/opt/toolchains/rk3588.cmake ./scripts/build.sh --clean
  ./scripts/build.sh --build-type Debug --build-dir build-debug -j 8
EOF
}

die() {
    echo "[ERROR] $*" >&2
    exit 1
}

warn() {
    echo "[WARN] $*" >&2
}

abspath() {
    local path="$1"
    if [ -d "${path}" ]; then
        (cd "${path}" && pwd)
    elif [ -f "${path}" ]; then
        printf '%s/%s\n' "$(cd "$(dirname "${path}")" && pwd)" "$(basename "${path}")"
    else
        printf '%s\n' "${path}"
    fi
}

normalize_toolchain_candidate() {
    local path="$1"
    if [ -d "${path}" ]; then
        printf '%s/%s\n' "${path%/}" "${TOOLCHAIN_NAME}"
    else
        printf '%s\n' "${path}"
    fi
}

resolve_toolchain() {
    local explicit=""
    local source=""
    local candidate=""

    if [ -n "${TOOLCHAIN_ARG}" ]; then
        explicit="${TOOLCHAIN_ARG}"
        source="--toolchain"
    elif [ -n "${TOOLCHAIN_FILE:-}" ]; then
        explicit="${TOOLCHAIN_FILE}"
        source="TOOLCHAIN_FILE"
    elif [ -n "${CMAKE_TOOLCHAIN_FILE:-}" ]; then
        explicit="${CMAKE_TOOLCHAIN_FILE}"
        source="CMAKE_TOOLCHAIN_FILE"
    elif [ -n "${M10_TOOLCHAIN_FILE:-}" ]; then
        explicit="${M10_TOOLCHAIN_FILE}"
        source="M10_TOOLCHAIN_FILE"
    fi

    if [ -n "${explicit}" ]; then
        candidate="$(normalize_toolchain_candidate "${explicit}")"
        if [ ! -f "${candidate}" ]; then
            die "Toolchain file not found: ${candidate} (from ${source})"
        fi
        TOOLCHAIN_FILE_RESOLVED="$(abspath "${candidate}")"
        TOOLCHAIN_SOURCE="${source}"
        return 0
    fi

    local lixin_dir="${LIXIN_UTILS_DIR:-${LIXIN_CXX_UTILS_DIR:-}}"
    if [ -n "${lixin_dir}" ]; then
        candidate="$(normalize_toolchain_candidate "${lixin_dir}")"
        if [ ! -f "${candidate}" ]; then
            die "LIXIN_UTILS_DIR is set to '${lixin_dir}', but '${candidate}' does not exist"
        fi
        TOOLCHAIN_FILE_RESOLVED="$(abspath "${candidate}")"
        TOOLCHAIN_SOURCE="LIXIN_UTILS_DIR"
        return 0
    fi

    local candidates=(
        "${PROJECT_DIR}/../lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "${PROJECT_DIR}/toolchains/${TOOLCHAIN_NAME}"
        "${PROJECT_DIR}/cmake/${TOOLCHAIN_NAME}"
        "${PROJECT_DIR}/3rd_party/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "${HOME:-}/Projects/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "${HOME:-}/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "${HOME:-}/Projects/"*/"${TOOLCHAIN_NAME}"
        "/opt/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "/opt/toolchains/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "/opt/toolchains/rk3588/${TOOLCHAIN_NAME}"
        "/usr/local/share/lixin_cxx_utils/${TOOLCHAIN_NAME}"
        "/usr/local/share/toolchains/rk3588/${TOOLCHAIN_NAME}"
        "/usr/local/lixin_cxx_utils/${TOOLCHAIN_NAME}"
    )

    for candidate in "${candidates[@]}"; do
        if [ -f "${candidate}" ]; then
            TOOLCHAIN_FILE_RESOLVED="$(abspath "${candidate}")"
            TOOLCHAIN_SOURCE="auto-detect"
            return 0
        fi
    done

    cat >&2 <<EOF
[ERROR] Cross toolchain not found (${TOOLCHAIN_NAME}).
  Tried, in order:
    - --toolchain <file|dir>
    - TOOLCHAIN_FILE / CMAKE_TOOLCHAIN_FILE / M10_TOOLCHAIN_FILE
    - LIXIN_UTILS_DIR / LIXIN_CXX_UTILS_DIR
    - ${PROJECT_DIR}/../lixin_cxx_utils/
    - \$HOME/Projects/lixin_cxx_utils/
    - /opt/, /opt/toolchains/, /usr/local/share/, /usr/local/
  Pass the toolchain explicitly, for example:
    TOOLCHAIN_FILE=/path/to/${TOOLCHAIN_NAME} $(basename "$0")
    LIXIN_UTILS_DIR=/path/to/lixin_cxx_utils $(basename "$0")
EOF
    exit 1
}

safe_clean_build_dir() {
    case "${BUILD_DIR}" in
        ""|"/"|"${PROJECT_DIR}"|"${HOME:-/__no_home__}")
            die "Refusing to remove unsafe build directory: '${BUILD_DIR}'"
            ;;
        /tmp|/home|/usr|/usr/local|/opt|/var|/var/tmp|/etc|/root|/mnt|/media|/srv|/data|/userdata)
            die "Refusing to remove protected directory: '${BUILD_DIR}'"
            ;;
    esac

    case "${PROJECT_DIR}/" in
        "${BUILD_DIR}/"*)
            die "Refusing to remove '${BUILD_DIR}': it contains the project directory"
            ;;
    esac

    if [ -d "${BUILD_DIR}" ] && [ ! -f "${BUILD_DIR}/CMakeCache.txt" ]; then
        local entries
        entries="$(ls -A "${BUILD_DIR}" 2>/dev/null || true)"
        if [ -n "${entries}" ]; then
            die "Refusing to remove '${BUILD_DIR}': it is not a CMake build tree (no CMakeCache.txt). Remove it manually if intended."
        fi
    fi

    if [ -e "${BUILD_DIR}" ]; then
        echo "[BUILD] Removing build directory: ${BUILD_DIR}"
        rm -rf -- "${BUILD_DIR}"
    fi
}

check_cached_configuration() {
    [ -f "${BUILD_DIR}/CMakeCache.txt" ] || return 0

    local cached_toolchain cached_generator
    cached_toolchain="$(sed -n 's/^CMAKE_TOOLCHAIN_FILE:[^=]*=//p' "${BUILD_DIR}/CMakeCache.txt" | head -n 1)"
    cached_generator="$(sed -n 's/^CMAKE_GENERATOR:INTERNAL=//p' "${BUILD_DIR}/CMakeCache.txt" | head -n 1)"

    if [ -n "${cached_toolchain}" ] && [ -e "${cached_toolchain}" ]; then
        local cached_abs resolved_abs
        cached_abs="$(abspath "${cached_toolchain}")"
        resolved_abs="$(abspath "${TOOLCHAIN_FILE_RESOLVED}")"
        if [ "${cached_abs}" != "${resolved_abs}" ]; then
            die "Build directory was configured with a different toolchain:
  cached:   ${cached_abs}
  selected: ${resolved_abs}
Re-run with --clean, or choose another --build-dir."
        fi
    fi

    if [ -n "${cached_generator}" ] && [ "${cached_generator}" != "${GENERATOR}" ]; then
        die "Build directory was configured with generator '${cached_generator}', but '${GENERATOR}' was requested.
Re-run with --clean, or choose another --build-dir."
    fi
}

while [ $# -gt 0 ]; do
    case "$1" in
        -t|--toolchain)
            [ $# -ge 2 ] || die "$1 requires an argument"
            TOOLCHAIN_ARG="$2"
            shift 2
            ;;
        -d|--build-dir)
            [ $# -ge 2 ] || die "$1 requires an argument"
            BUILD_DIR="$2"
            shift 2
            ;;
        -b|--build-type)
            [ $# -ge 2 ] || die "$1 requires an argument"
            BUILD_TYPE="$2"
            shift 2
            ;;
        -j|--jobs)
            [ $# -ge 2 ] || die "$1 requires an argument"
            JOBS="$2"
            shift 2
            ;;
        --clean)
            CLEAN=true
            shift
            ;;
        -v|--verbose)
            VERBOSE=true
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        release|Release)
            BUILD_TYPE="Release"
            shift
            ;;
        debug|Debug)
            BUILD_TYPE="Debug"
            shift
            ;;
        *)
            echo "[ERROR] Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

case "${BUILD_DIR}" in
    /*) ;;
    *) BUILD_DIR="${PROJECT_DIR}/${BUILD_DIR}" ;;
esac

[ -n "${BUILD_DIR}" ] || die "Build directory must not be empty"
if command -v realpath >/dev/null 2>&1 && realpath -m -- / >/dev/null 2>&1; then
    BUILD_DIR="$(realpath -m -- "${BUILD_DIR}")"
else
    while [ "${BUILD_DIR}" != "/" ] && [ "${BUILD_DIR%/}" != "${BUILD_DIR}" ]; do
        BUILD_DIR="${BUILD_DIR%/}"
    done
fi
[ -n "${BUILD_DIR}" ] || die "Build directory must not be empty"

[ -n "${BUILD_TYPE}" ] || die "Build type must not be empty"
if [ -n "${JOBS}" ]; then
    case "${JOBS}" in
        *[!0-9]*|"") die "--jobs must be a positive integer" ;;
    esac
    [ "${JOBS}" -gt 0 ] || die "--jobs must be a positive integer"
fi

resolve_toolchain

if [ "${CLEAN}" = true ]; then
    safe_clean_build_dir
fi

mkdir -p "${BUILD_DIR}"
check_cached_configuration

echo "[BUILD] Target:    RK3588 (aarch64)"
echo "[BUILD] Source:    ${PROJECT_DIR}"
echo "[BUILD] Build dir: ${BUILD_DIR}"
echo "[BUILD] Type:      ${BUILD_TYPE}"
echo "[BUILD] Generator: ${GENERATOR}"
echo "[BUILD] Toolchain: ${TOOLCHAIN_FILE_RESOLVED} (${TOOLCHAIN_SOURCE})"

cmake_args=(
    -S "${PROJECT_DIR}"
    -B "${BUILD_DIR}"
    -G "${GENERATOR}"
    "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}"
    "-DCMAKE_TOOLCHAIN_FILE=${TOOLCHAIN_FILE_RESOLVED}"
)

cmake "${cmake_args[@]}"

build_args=(--build "${BUILD_DIR}" --config "${BUILD_TYPE}")
if [ -n "${JOBS}" ]; then
    build_args+=(--parallel "${JOBS}")
fi
if [ "${VERBOSE}" = true ]; then
    build_args+=(--verbose)
fi

cmake "${build_args[@]}"

echo "[BUILD] Artifacts:"
for artifact in m10_single_server m10_demo librk_m10_af.a test_batch0_safety test_pre_approach; do
    if [ -f "${BUILD_DIR}/${artifact}" ]; then
        printf '  %s\n' "${BUILD_DIR}/${artifact}"
    fi
done

echo "[BUILD] Completed successfully."
