#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [[ -d "${ROOT_DIR}/.venv/bin" ]]; then
    export PATH="${ROOT_DIR}/.venv/bin:${PATH}"
fi
export ZEPHYR_BASE="${ZEPHYR_BASE:-${ROOT_DIR}/sdk/zephyr}"
export ZEPHYR_SDK_INSTALL_DIR="${ZEPHYR_SDK_INSTALL_DIR:-${ROOT_DIR}/toolchain/zephyr-sdk-1.0.1}"
export ZEPHYR_TOOLCHAIN_VARIANT="zephyr"

ARTIFACTS_DIR="${ROOT_DIR}/artifacts"
BUILD_ROOT="${ROOT_DIR}/build"
CONTROLLER="${BRIDGE_CONTROLLER:-zephyr}"
case "${CONTROLLER}" in
    zephyr) ;;
    sdc|sdc_fal)
        BUILD_ROOT="${BUILD_ROOT}/${CONTROLLER}"
        ARTIFACTS_DIR="${ARTIFACTS_DIR}/${CONTROLLER}"
        ;;
    *)
        echo "Unknown BRIDGE_CONTROLLER: ${CONTROLLER} (use zephyr, sdc or sdc_fal)" >&2
        exit 1
        ;;
esac
mkdir -p "${ARTIFACTS_DIR}" "${BUILD_ROOT}"

build_variant() {
    local name="$1"
    local extra_conf="$2"
    local extra_dtc="$3"
    local bdir="${BUILD_ROOT}/${name}"

    local cmake_args=("-DBOARD_ROOT=${ROOT_DIR}")
    if [[ "${CONTROLLER}" == zephyr ]]; then
        extra_dtc+=";${ROOT_DIR}/boards/nice_nano_zephyr_ll.overlay"
        extra_conf="${extra_conf:+${extra_conf};}${ROOT_DIR}/conf/zephyr_ll.conf"
    else
        cmake_args+=("-DCONFIG_BT_CTLR_SDC_MAX_CONN_EVENT_LEN_DEFAULT=1500")
        if [[ "${CONTROLLER}" == sdc_fal ]]; then
            cmake_args+=("-DCONFIG_BRIDGE_BONDED_AUTO_CONNECT=y")
        fi
    fi
    cmake_args+=("-DDTC_OVERLAY_FILE=${extra_dtc}")
    if [[ -n "${extra_conf}" ]]; then
        cmake_args+=("-DEXTRA_CONF_FILE=${extra_conf}")
    fi

    echo "=== Building variant: ${name} (${CONTROLLER}) ==="
    west build -p auto -d "${bdir}" -b nice_nano@2.0.0 "${ROOT_DIR}" -- "${cmake_args[@]}"

    local uf2=""
    if [[ -f "${bdir}/xbox-nano-bridge/zephyr/xbox_nano_bridge.uf2" ]]; then
        uf2="${bdir}/xbox-nano-bridge/zephyr/xbox_nano_bridge.uf2"
    elif [[ -f "${bdir}/zephyr/xbox_nano_bridge.uf2" ]]; then
        uf2="${bdir}/zephyr/xbox_nano_bridge.uf2"
    else
        echo "ERROR: Could not locate xbox_nano_bridge.uf2 in ${bdir}" >&2
        exit 1
    fi

    cp "${uf2}" "${ARTIFACTS_DIR}/xbox_nano_bridge_${name}.uf2"
    echo ">>> Wrote ${ARTIFACTS_DIR}/xbox_nano_bridge_${name}.uf2"
}

TARGETS=("$@")
if [[ ${#TARGETS[@]} -eq 0 ]]; then
    TARGETS=("release" "debug" "niceview" "niceview_debug")
fi

for t in "${TARGETS[@]}"; do
    case "${t}" in
        release)
            build_variant "release" "" \
                "${ROOT_DIR}/boards/nice_nano.overlay"
            ;;
        debug)
            build_variant "debug" "${ROOT_DIR}/conf/debug.conf" \
                "${ROOT_DIR}/boards/nice_nano.overlay;${ROOT_DIR}/boards/nice_nano_debug.overlay"
            ;;
        niceview)
            build_variant "niceview" "${ROOT_DIR}/conf/nice_view.conf" \
                "${ROOT_DIR}/boards/nice_nano.overlay;${ROOT_DIR}/boards/nice_nano_nice_view.overlay"
            ;;
        niceview_debug)
            build_variant "niceview_debug" "${ROOT_DIR}/conf/nice_view.conf;${ROOT_DIR}/conf/debug.conf" \
                "${ROOT_DIR}/boards/nice_nano.overlay;${ROOT_DIR}/boards/nice_nano_nice_view.overlay;${ROOT_DIR}/boards/nice_nano_debug.overlay"
            ;;
        *)
            echo "Unknown target: ${t}" >&2
            echo "Valid targets: release debug niceview niceview_debug" >&2
            exit 1
            ;;
    esac
done

echo ""
echo "All requested builds complete:"
ls -lh "${ARTIFACTS_DIR}"/*.uf2
