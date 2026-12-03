#!/usr/bin/env bash
# shellcheck disable=SC1091 # no need to follow references to other shell scripts

set -e

if [ -n "${VTS_RUNNER_LOADED:-}" ]; then
  return 0
fi
VTS_RUNNER_LOADED=1

# shellcheck disable=SC2034 # exit code is used in the err trap
EXIT_CODE=1
VKMS_DIR="/config/vkms/my-vkms"

if [[ -z ${CI_PROJECT_DIR} ]]; then
    CI_PROJECT_DIR="$(dirname "${0}")/../.."
fi

source "${CI_PROJECT_DIR}/.ci/android/launch-cvd.sh"

function print_vkms_config() {
  _print_connector_type() {
    case "$1" in
      1)  echo "VGA" ;;
      10) echo "DP" ;;
      11) echo "HDMI-A" ;;
      12) echo "HDMI-B" ;;
      14) echo "eDP" ;;
      15) echo "VIRTUAL" ;;
      16) echo "DSI" ;;
      17) echo "DPI" ;;
      18) echo "WRITEBACK" ;;
      *)  echo "UNKNOWN($1)" ;;
    esac
  }
  _print_connector_status() {
    case "$1" in
      1) echo "connected" ;;
      2) echo "disconnected" ;;
      3) echo "unknown" ;;
      *) echo "UNKNOWN($1)" ;;
    esac
  }

  _print_plane_type() {
    case "$1" in
      0) echo "overlay" ;;
      1) echo "primary" ;;
      2) echo "cursor" ;;
      *) echo "UNKNOWN($1)" ;;
    esac
  }

  _to_boolean_string() {
    case "$1" in
      0) echo "false" ;;
      1) echo "true" ;;
      *) echo "UNKNOWN($1)" ;;
    esac
  }

  local full_path=""
  local base_name="" # (e.g., type or status)
  local numeric_value=""
  local human_readable_value=""

  while IFS='=' read -r full_path numeric_value; do
    [ -n "$full_path" ] || continue
    numeric_value="${numeric_value//[[:space:]]/}"
    base_name="${full_path##*/}"
    human_readable_value="$numeric_value"

    case "$full_path" in
      */connectors/*)
        case "$base_name" in
          type)
            human_readable_value=$(_print_connector_type "$numeric_value") ;;
          status)
            human_readable_value=$(_print_connector_status "$numeric_value") ;;
        esac
        ;;
      */encoders/*)
        case "$base_name" in
        type)
          human_readable_value="VIRTUAL" ;;
        esac
        ;;
      */crtcs/*)
        case "$base_name" in
          writeback)
            human_readable_value=$(_to_boolean_string "$numeric_value") ;;
        esac
        ;;
      */planes/*)
        case "$base_name" in
          type)
            human_readable_value=$(_print_plane_type "$numeric_value") ;;
          enabled)
            human_readable_value=$(_to_boolean_string "$numeric_value") ;;
        esac
        ;;
      "${VKMS_DIR}/enabled")
          human_readable_value=$(_to_boolean_string "$numeric_value")
        ;;
    esac

    echo "$full_path: $human_readable_value"
  done < <(
    adb shell "find ${VKMS_DIR} -type f \( -name type -o -name status -o -name writeback -o -name enabled \) 2>/dev/null | sort | while IFS= read -r f; do v=''; IFS= read -r v 2>/dev/null < \"\$f\" || true; printf '%s=%s\n' \"\$f\" \"\$v\"; done" | tr -d '\r'
  )
}

function stop_hwc() {
  adb shell setprop ctl.stop surfaceflinger
  adb shell setprop ctl.stop vendor.hwcomposer-3
  local retries=30
  while [ $retries -gt 0 ]; do
    local sf_svc hwc_svc
    sf_svc=$(adb shell getprop init.svc.surfaceflinger 2>/dev/null | tr -d '\r')
    hwc_svc=$(adb shell getprop init.svc.vendor.hwcomposer-3 2>/dev/null | tr -d '\r')
    if [ "$sf_svc" = "stopped" ] && [ "$hwc_svc" = "stopped" ]; then
      break
    fi
    sleep 0.5
    retries=$((retries - 1))
  done
  echo "hwcomposer-3: $(adb shell getprop init.svc.vendor.hwcomposer-3 2>/dev/null | tr -d '\r')"
  echo "surfaceflinger: $(adb shell getprop init.svc.surfaceflinger 2>/dev/null | tr -d '\r')"
}

function start_hwc() {
  adb shell setprop ctl.start vendor.hwcomposer-3
  adb shell setprop ctl.start surfaceflinger
  local retries=30
  while [ $retries -gt 0 ]; do
    local sf_svc hwc_svc
    sf_svc=$(adb shell getprop init.svc.surfaceflinger 2>/dev/null | tr -d '\r')
    hwc_svc=$(adb shell getprop init.svc.vendor.hwcomposer-3 2>/dev/null | tr -d '\r')
    if [ "$sf_svc" = "running" ] && [ "$hwc_svc" = "running" ]; then
      break
    fi
    sleep 0.5
    retries=$((retries - 1))
  done
  echo "hwcomposer-3: $(adb shell getprop init.svc.vendor.hwcomposer-3 2>/dev/null | tr -d '\r')"
  echo "surfaceflinger: $(adb shell getprop init.svc.surfaceflinger 2>/dev/null | tr -d '\r')"
}

function reload_vkms() {
  local enable_cursor=${1:-true}
  local enable_overlay=${2:-true}
  local enable_writeback=${3:-true}

  # validate true/false only
  case "$enable_cursor"    in true|false) ;; *) echo "arg1 enable_cursor must be true or false" >&2; exit 1 ;; esac
  case "$enable_overlay"   in true|false) ;; *) echo "arg2 enable_overlay must be true or false" >&2; exit 1 ;; esac
  case "$enable_writeback" in true|false) ;; *) echo "arg3 enable_writeback must be true or false" >&2; exit 1 ;; esac

  safe_adb root

  stop_hwc
  if adb shell "[ -d ${VKMS_DIR} ]"; then
    adb shell /data/local/tmp/teardown_vkms || true
    # Re-stop HWC in case teardown_vkms restarted it before module unload.
    stop_hwc
  fi
  if adb shell "[ -d ${VKMS_DIR} ]"; then
    adb shell "echo 0 > ${VKMS_DIR}/enabled 2>/dev/null || true"
    adb shell "find ${VKMS_DIR} -type l -delete >/dev/null 2>&1 || true"
    adb shell "find ${VKMS_DIR} -depth -mindepth 2 -type d -exec rmdir {} + 2>/dev/null || true"
    adb shell "rmdir ${VKMS_DIR} 2>/dev/null || true"
  fi
  if adb shell "lsmod | grep -q '^vkms '"; then
    adb shell rmmod vkms
  fi
  if adb shell "lsmod | grep -q '^vkms '"; then
    echo "ERROR: vkms module still loaded after rmmod" >&2
    return 1
  fi
  adb logcat -b events -d | grep -iE 'rescue|watchdog|fatal' || true

  adb shell /vendor/bin/modprobe -d /vendor/lib/modules vkms \
    enable_cursor="${enable_cursor}" \
    enable_overlay="${enable_overlay}" \
    enable_writeback="${enable_writeback}" \
    create_default_dev=false

  adb shell lsmod | grep vkms
  adb shell ls /dev/dri/
  echo "Reloaded vkms module."

  start_hwc
  safe_adb root

  unset CONNECTOR_TYPES
}

function configure_vkms()
{
  local config_command="--config"
  # local enable_writeback=0 # setup_vkms does this by default
  # local create_cursor_plane=1 # setup_vkms does this by default
  local overlay_planes=1 # create one overlay plane per pipeline

  # VGA=1, DP=10, HDMIA=11, HDMIB=12, eDP=14, VIRTUAL=15, DSI=16, DPI=17, WRITEBACK=18
  local connector_types=("eDP")
  if [ -n "${CONNECTOR_TYPES:-}" ]; then
    read -r -a connector_types <<<"${CONNECTOR_TYPES}"
  fi
  local type
  for type in "${connector_types[@]}"; do
    case "$type" in
      VGA|DP|HDMIA|HDMIB|eDP|VIRTUAL|DSI|DPI|WRITEBACK) ;;
      *)
        echo "connector_types contains invalid value '$type'" >&2
        exit 1
        ;;
    esac
    config_command+=" ${type},${overlay_planes}"
  done
  echo "Running config_command:" "${config_command[@]}"

  adb shell /data/local/tmp/setup_vkms_connectors_for_atest "${config_command}"

  echo -n "vendor.hwc.drm.device is set to: "
  adb shell getprop vendor.hwc.drm.device
  adb shell ls /sys/class/drm/card1
  print_vkms_config
}

function run_vts() {
  if [[ -z ${1-} ]]; then
    echo "run_vts: missing required argument <test_name>"
    return 1
  fi
  local test_name=$1
  local assumption_failures_file_name=${2:-vts-assumption-failures.txt}
  local gtest_filter=${3:-${GTEST_FILTER:-}}
  local results_log="vts_results_${test_name}"
  adb shell stop surfaceflinger
  adb logcat -c

  local gtest_filter_arg=""
  if [[ -n "${gtest_filter}" ]]; then
    gtest_filter_arg=" --gtest_filter=${gtest_filter}"
  fi

  ADB_TEST_CMD="(MESA_SHADER_CACHE_DIR=/data/local/tmp/ /data/local/tmp/VtsHalGraphicsComposer3_TargetTest${gtest_filter_arg} 2>&1 \
    | tee /data/local/tmp/${results_log})"

  set +e
  local TIMED_OUT=0
  # If drm-hwcomposer crashes, the test may timeout rather than fail
  timeout -k 30s 3m adb shell "${ADB_TEST_CMD}"
  TIMED_OUT=$?
  if [[ "$TIMED_OUT" -ne 0 ]]; then
      adb logcat -d | grep -E "hwc|VtsHalGraphicsComposer3_TargetTest|ActivityManager" > "${RESULTS_DIR}/vts_results_${test_name}.timeout"
      echo "${test_name} timed out."
  fi
  adb logcat -d > "${RESULTS_DIR}/logcat_${test_name}.txt" || true
  if [[ "$TIMED_OUT" -ne 0 ]]; then
    adb shell "pkill -l 9 -f '[V]tsHalGraphicsComposer3_TargetTest' >/dev/null 2>&1 || true"
  fi

  adb pull "/data/local/tmp/${results_log}" "${RESULTS_DIR}"
  [ -s "${RESULTS_DIR}/${results_log}" ]
  MISSING_RESULTS=$?
  if [ "${MISSING_RESULTS}" -ne 0 ]; then
    echo "Missing results."
    return "${MISSING_RESULTS}";
  fi

  local actual_assumption_failures_file="vts_results_${test_name}_actual_assumption_failures.txt"
  sed -n '/\[ *SKIPPED *\].*listed below:/,$p' \
    "${RESULTS_DIR}/${results_log}" | sed '1d' \
    | sed -nE 's/^\[[[:space:]]*SKIPPED[[:space:]]*\][[:space:]]*(.*)$/\1/p' \
    > "${RESULTS_DIR}/${actual_assumption_failures_file}"

  check_expected_assumption_failures \
    "${CI_PROJECT_DIR}/.ci/android/${assumption_failures_file_name}" \
    "${RESULTS_DIR}/${actual_assumption_failures_file}"
  UNEXPECTED_ASSUMPTION_FAILURES=$?

  # shellcheck disable=SC2251 # don't exit on failure
  ! grep -i "FAILED" "${RESULTS_DIR}/${results_log}"
  FAILED_TESTS=$?
  if [ "${FAILED_TESTS}" -ne 0 ]; then
    echo "Failed tests."
  fi

  [ "${TIMED_OUT}" = "0" ] && \
  [ "${FAILED_TESTS}" = "0" ] && \
  [ "${UNEXPECTED_ASSUMPTION_FAILURES}" = "0" ]
  return $?
}

safe_adb root
safe_adb push "/${BINARIES_DIR}/VtsHalGraphicsComposer3_TargetTest" /data/local/tmp/
safe_adb push "/${BINARIES_DIR}/setup_vkms_connectors_for_atest" /data/local/tmp/
safe_adb push "/${BINARIES_DIR}/teardown_vkms" /data/local/tmp/
