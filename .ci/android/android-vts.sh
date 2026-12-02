#!/usr/bin/env bash
# shellcheck disable=SC1090 # suite script paths are built dynamically
# shellcheck disable=SC1091 # no need to follow references to other shell scripts

set -e

EXIT_CODE=1

if [[ -z ${CI_PROJECT_DIR:-} ]]; then
  CI_PROJECT_DIR="$(dirname "${0}")/../.."
fi

source "${CI_PROJECT_DIR}/.ci/android/vts-runner.sh"

if [ "$#" -gt 0 ]; then
  VTS_SUITE_LIST=("$@")
elif [ -n "${VTS_SUITES:-}" ]; then
  read -r -a VTS_SUITE_LIST <<<"${VTS_SUITES}"
else
  # crosvm must precede VKMS suites because VKMS suites set
  # vendor.hwc.drm.device and restart vendor.hwcomposer-3.
  VTS_SUITE_LIST=(crosvm multi-display headless writeback)
fi

OVERALL_EXIT=0
for suite in "${VTS_SUITE_LIST[@]}"; do
  suite="${suite%.sh}"
  suite_script="${CI_PROJECT_DIR}/.ci/android/${suite}.sh"
  if [ ! -f "${suite_script}" ]; then
    echo "ERROR: Unknown VTS suite script '${suite_script}'" >&2
    OVERALL_EXIT=1
    continue
  fi

  set -e
  source "${suite_script}"
  if [ "${EXIT_CODE:-1}" -ne 0 ]; then
    echo "VTS suite '${suite}': FAIL (exit ${EXIT_CODE:-1})" >&2
    OVERALL_EXIT=1
  else
    echo "VTS suite '${suite}': PASS"
  fi
done

# shellcheck disable=SC2034
export EXIT_CODE="${OVERALL_EXIT}"
exit "${OVERALL_EXIT}"
