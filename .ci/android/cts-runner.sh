#!/usr/bin/env bash
# shellcheck disable=SC1091 # no need to follow references to other shell scripts

set -e

EXIT_CODE=1

if [[ -z ${CI_PROJECT_DIR:-} ]]; then
    CI_PROJECT_DIR="$(dirname "${0}")/../.."
fi

# Keep shard keys in sync with android-cts.parallel.matrix.CTS_SHARD in .gitlab-ci.yml (verified by .ci/check-build-sync.py).
declare -A CTS_SHARD_MODULES=(
  [display]="CtsDisplayTestCases"
  [graphics]="CtsGraphicsTestCases"
)
ALL_SHARD_MODULES="$(printf '%s\n' "${CTS_SHARD_MODULES[@]}" | sort | paste -sd'|' -)"
ALL_SHARDS_REGEX="^x86_64 (${ALL_SHARD_MODULES})([[:space:]]|\$)"

CTS_SHARD="${CTS_SHARD:-all}"
if [ "${CTS_SHARD}" = "all" ]; then
  SHARD_REGEX='.'
elif [[ "${CTS_SHARD}" =~ ^[a-z0-9_-]+$ ]] && [ -n "${CTS_SHARD_MODULES[${CTS_SHARD}]+x}" ]; then
  SHARD_REGEX="^x86_64 (${CTS_SHARD_MODULES[${CTS_SHARD}]})([[:space:]]|\$)"
else
  VALID_SHARDS="$(printf '%s\n' "${!CTS_SHARD_MODULES[@]}" | sort | paste -sd',' - | sed 's/,/, /g')"
  echo "ERROR: Unknown CTS_SHARD '${CTS_SHARD}' (expected: all, ${VALID_SHARDS})" >&2
  exit 1
fi

INCLUDE_FILE="${CI_PROJECT_DIR}/.ci/android/cts-includes.txt"
EXCLUDE_FILE="${CI_PROJECT_DIR}/.ci/android/cts-excludes.txt"
ASSUMPTION_FAILURES_SRC="${CI_PROJECT_DIR}/.ci/android/cts-assumption-failures.txt"

CTS_FILTER_ARGS=()
INCLUDE_MODULES=()
INCLUDE_COUNT=0
while IFS= read -r filter; do
  if [[ ! "${filter}" =~ ${ALL_SHARDS_REGEX} ]]; then
    echo "ERROR: Unmapped CTS entry in ${INCLUDE_FILE}: ${filter}" >&2
    exit 1
  fi
  if [[ "${filter}" =~ ${SHARD_REGEX} ]]; then
    CTS_FILTER_ARGS+=(--include-filter "$filter")
    INCLUDE_COUNT=$((INCLUDE_COUNT + 1))
    read -r _ mod _ <<<"${filter}"
    INCLUDE_MODULES+=("${mod}")
  fi
done < <(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' "$INCLUDE_FILE" | grep -v -E '^(#|$)' || true)

if [ "${INCLUDE_COUNT}" -eq 0 ]; then
  echo "ERROR: No CTS include filters matched CTS_SHARD='${CTS_SHARD}'" >&2
  exit 1
fi

EXPECTED_MODULES=$(printf '%s\n' "${INCLUDE_MODULES[@]}" | sort -u | wc -l)
if [ "${EXPECTED_MODULES}" -le 0 ]; then
  echo "ERROR: Failed to determine expected CTS module count for CTS_SHARD='${CTS_SHARD}'" >&2
  exit 1
fi

if [ -e "$EXCLUDE_FILE" ]; then
  while IFS= read -r filter; do
    if [[ ! "${filter}" =~ ${ALL_SHARDS_REGEX} ]]; then
      echo "ERROR: Unmapped CTS entry in ${EXCLUDE_FILE}: ${filter}" >&2
      exit 1
    fi
    if [[ "${filter}" =~ ${SHARD_REGEX} ]]; then
      CTS_FILTER_ARGS+=(--exclude-filter "$filter")
    fi
  done < <(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' "$EXCLUDE_FILE" | grep -v -E '^(#|$)' || true)
fi

EXPECTED_ASSUMPTION_FAILURES_LINES=()
if [ -e "$ASSUMPTION_FAILURES_SRC" ]; then
  while IFS= read -r line; do
    if [[ ! "${line}" =~ ${ALL_SHARDS_REGEX} ]]; then
      echo "ERROR: Unmapped CTS entry in ${ASSUMPTION_FAILURES_SRC}: ${line}" >&2
      exit 1
    fi
    if [[ "${line}" =~ ${SHARD_REGEX} ]]; then
      EXPECTED_ASSUMPTION_FAILURES_LINES+=("${line}")
    fi
  done < <(sed -e 's/^[[:space:]]*//' -e 's/[[:space:]]*$//' "$ASSUMPTION_FAILURES_SRC" | grep -v -E '^(#|$)' || true)
fi

export NEED_ANDROID_CTS=1
source "${CI_PROJECT_DIR}/.ci/android/launch-cvd.sh"

fdo_log_section_start_collapsed run_android_cts "run_android_cts"

set +e
# Bound cts-tradefed to 25m (normal 387-test run is ~7m) so an init/shutdown
# deadlock (e.g. LowDiskSpaceException in CommandScheduler, job #115382266)
# cannot hold the Cuttlefish container open for 48m, and point java.io.tmpdir
# into CVD_TMP_DIR so Tradefed/OLC temp files stay out of container /tmp.
JAVA_TOOL_OPTIONS="-Djava.io.tmpdir=${CVD_TMP_DIR}" \
  timeout -k 30s 25m "${TOOLS_ROOT}/android-cts/tools/cts-tradefed" \
  run commandAndExit cts-dev \
  "${CTS_FILTER_ARGS[@]}" --log-level-display ASSERT
CTS_STATUS=$?
if [ "${CTS_STATUS}" -eq 124 ]; then
  EXIT_CODE=124
  exit 124
fi

cp -r "${TOOLS_ROOT}/android-cts/results/latest"/* "${RESULTS_DIR}" 2>/dev/null || true
cp -r "${TOOLS_ROOT}/android-cts/logs/latest"/* "${RESULTS_DIR}" 2>/dev/null || true

ACTUAL_ASSUMPTION_FAILURES_FILE="${RESULTS_DIR}/cts_results_actual_assumption_failures.txt"
awk '
  /<Module / {
    match($0, /name="[^"]+"/); mod = substr($0, RSTART + 6, RLENGTH - 7)
    match($0, /abi="[^"]+"/);  abi = substr($0, RSTART + 5, RLENGTH - 6)
  }
  /<TestCase / {
    match($0, /name="[^"]+"/); tc = substr($0, RSTART + 6, RLENGTH - 7)
  }
  /<Test / && /result="ASSUMPTION_FAILURE"/ {
    match($0, /name="[^"]+"/); test = substr($0, RSTART + 6, RLENGTH - 7)
    print abi, mod, tc "#" test
  }
' "${RESULTS_DIR}/test_result.xml" > "${ACTUAL_ASSUMPTION_FAILURES_FILE}"

EXPECTED_ASSUMPTION_FAILURES_FILE="${CVD_TMP_DIR}/cts-assumption-failures.txt"
if [ "${#EXPECTED_ASSUMPTION_FAILURES_LINES[@]}" -gt 0 ]; then
  printf '%s\n' "${EXPECTED_ASSUMPTION_FAILURES_LINES[@]}" > "${EXPECTED_ASSUMPTION_FAILURES_FILE}"
else
  : > "${EXPECTED_ASSUMPTION_FAILURES_FILE}"
fi

check_expected_assumption_failures \
  "${EXPECTED_ASSUMPTION_FAILURES_FILE}" \
  "${ACTUAL_ASSUMPTION_FAILURES_FILE}"
UNEXPECTED_ASSUMPTION_FAILURES=$?

# Even if there are failed tests, eval will exit with 0, so check for failures manually.
SUMMARY_FILE="${RESULTS_DIR}"/invocation_summary.txt

# Parse a line like `1/2 modules completed` to check that all expected modules completed
COMPLETED_MODULES=$(sed -n -e '/modules completed/s/^\([0-9]\+\)\/\([0-9]\+\) .*$/\1/p' "${SUMMARY_FILE}" | tail -n 1)
AVAILABLE_MODULES=$(sed -n -e '/modules completed/s/^\([0-9]\+\)\/\([0-9]\+\) .*$/\2/p' "${SUMMARY_FILE}" | tail -n 1)
[ -n "${COMPLETED_MODULES}" ] && \
[ "${COMPLETED_MODULES}" = "${AVAILABLE_MODULES}" ] && \
[ "${COMPLETED_MODULES}" -eq "${EXPECTED_MODULES}" ]
# shellcheck disable=SC2319  # False-positive see https://github.com/koalaman/shellcheck/issues/2937#issuecomment-2660891195
MODULES_FAILED=$?

[ "$(grep "^FAILED" "${SUMMARY_FILE}" | tr -d ' ' | cut -d ':' -f 2)" = "0" ]
TESTS_FAILED=$?

[ "${MODULES_FAILED}" = "0" ] && \
[ "${TESTS_FAILED}" = "0" ] && \
[ "${UNEXPECTED_ASSUMPTION_FAILURES}" = "0" ]
# shellcheck disable=SC2034
EXIT_CODE=$?
set -e

fdo_log_section_end run_android_cts
