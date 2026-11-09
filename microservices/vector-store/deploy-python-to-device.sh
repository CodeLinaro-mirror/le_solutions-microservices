#!/usr/bin/env bash

# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
# SPDX-License-Identifier: BSD-3-Clause-Clear

# Deploy Python client sources, requirements, a venv, and configured images over ADB.
# Run: bash deploy-python-to-device.sh [DEVICE_SERIAL [DEVICE_DIRECTORY]]
# Or source this file and call deploy_python_to_device with the same arguments.
# No Docker changes, indexing, or removal of existing device images/venvs.

deploy_python_usage() {
    printf 'Usage: deploy_python_to_device [DEVICE_SERIAL [DEVICE_DIRECTORY]]\n'
    printf 'Or: bash deploy-python-to-device.sh [DEVICE_SERIAL [DEVICE_DIRECTORY]]\n'
    printf 'Device priority: argument, ADB_DEVICE, then deploy_config.json DEVICE_ID.\n'
    printf 'Default device directory: /data/local/tmp/image-search\n'
    printf 'PC image directory: deploy_config.json IMAGES_DIR (default: client sample-images).\n'
    printf 'IMAGES_DIR may be absolute or relative to deploy_config.json; PNG/JPEG subdirectories are supported.\n'
    printf 'Requires device ARM64 Linux, CPython >= 3.12, glibc >= 2.28, venv, ssl and zlib; ensurepip is not needed.\n'
    printf 'Detects the device Python version and selects matching wheels; free-threaded Python is not supported.\n'
    printf 'Uses supplied wheels or downloads them on the PC using python3/pip.\n'
    printf 'A dedicated /tmp/image-search directory is also supported.\n'
}

deploy_python_error() {
    printf 'Error: %s\n' "$*" >&2
    return 1
}

deploy_python_config_device() {
    local CONFIG_FILE="$1"
    if [[ ! -f "$CONFIG_FILE" ]]; then
        deploy_python_error "Missing $CONFIG_FILE; supply a device serial or set ADB_DEVICE."
        return 1
    fi
    if ! command -v jq >/dev/null 2>&1; then
        deploy_python_error "Install jq to read deploy_config.json, or supply a device serial."
        return 1
    fi
    local DEVICE_ID
    if ! DEVICE_ID=$(jq -er '.DEVICE_ID | select(type == "string" and length > 0)' "$CONFIG_FILE"); then
        deploy_python_error "Cannot read DEVICE_ID from '$CONFIG_FILE': use valid JSON with a nonempty string DEVICE_ID."
        return 1
    fi
    printf '%s\n' "$DEVICE_ID"
}

deploy_python_config_images() {
    local CONFIG_FILE="$1"
    local CLIENT_DIR="$2"
    local IMAGES_DIR="$CLIENT_DIR/sample-images"

    if [[ -f "$CONFIG_FILE" ]]; then
        if ! command -v jq >/dev/null 2>&1; then
            deploy_python_error "Install jq to read IMAGES_DIR from '$CONFIG_FILE'."
            return 1
        fi
        if ! IMAGES_DIR=$(jq -er --arg default "$IMAGES_DIR" '
            if type != "object" then error("Expected a JSON object")
            else
                (if has("IMAGES_DIR") then .IMAGES_DIR else $default end)
                | select(type == "string" and length > 0)
                | select((contains("\u0000") or test("[\r\n]")) | not)
            end
        ' "$CONFIG_FILE"); then
            deploy_python_error "Cannot read IMAGES_DIR from '$CONFIG_FILE': use valid JSON and a nonempty path string without NULs or line breaks."
            return 1
        fi
    fi
    # Relative configured paths are based on the config location, not the PC's
    # current directory. Keep the path quoted during validation and ADB transfer.
    if [[ "$IMAGES_DIR" != /* ]]; then
        IMAGES_DIR="${CONFIG_FILE%/*}/$IMAGES_DIR"
    fi
    printf '%s\n' "$IMAGES_DIR"
}

deploy_python_run_local() {
    local DESCRIPTION="$1"
    local STATUS
    shift
    if "$@"; then
        return 0
    else
        STATUS=$?
        deploy_python_error "$DESCRIPTION (status $STATUS)."
        return "$STATUS"
    fi
}

deploy_python_validate_files() {
    local CLIENT_DIR="$1"
    local IMAGES_DIR="${2:-$CLIENT_DIR/sample-images}"
    local FILE
    local IMAGE
    for FILE in src/image_search.py src/client.py src/main.py src/__init__.py \
        requirements.txt vector_store_client_config.json; do
        if [[ ! -f "$CLIENT_DIR/$FILE" ]]; then
            deploy_python_error "Missing client file: '$CLIENT_DIR/$FILE'."
            return 1
        fi
    done
    if [[ ! -d "$IMAGES_DIR" ]]; then
        deploy_python_error "Missing image directory: '$IMAGES_DIR'; check deploy_config.json IMAGES_DIR."
        return 1
    fi
    if ! IMAGE=$(find "$IMAGES_DIR" -type f \
        \( -iname '*.jpg' -o -iname '*.jpeg' -o -iname '*.png' \) -print -quit); then
        deploy_python_error "Cannot inspect image directory '$IMAGES_DIR'."
        return 1
    fi
    if [[ -z "$IMAGE" ]]; then
        deploy_python_error "No PNG/JPEG images found in '$IMAGES_DIR' or its subdirectories."
        return 1
    fi
}

deploy_python_run_remote() {
    local DEVICE="$1"
    local COMMAND="$2"
    local DESCRIPTION="${3:-Remote command}"
    local OUTPUT
    local STATUS
    local MARKER="__IMAGE_SEARCH_DEPLOY_OK__"

    # Some older ADB devices do not propagate remote command failure statuses.
    # Print the success marker only when the complete remote command succeeds.
    if OUTPUT=$(adb -s "$DEVICE" shell "$COMMAND && printf '\n$MARKER\n'" 2>&1); then
        STATUS=0
    else
        STATUS=$?
        printf '%s\n' "$OUTPUT" >&2
        deploy_python_error "$DESCRIPTION failed on device '$DEVICE': ADB/remote status $STATUS. See the device diagnostic above."
        printf 'Failed command: %s\n' "$COMMAND" >&2
        return "$STATUS"
    fi
    OUTPUT="${OUTPUT//$'\r'/}"
    if [[ "${OUTPUT##*$'\n'}" != "$MARKER" ]]; then
        printf '%s\n' "$OUTPUT" >&2
        deploy_python_error "$DESCRIPTION failed on device '$DEVICE': no success confirmation received."
        printf 'Failed command: %s\n' "$COMMAND" >&2
        return 1
    fi
    printf '%s\n' "${OUTPUT%"$MARKER"}"
}

deploy_python_check_device() {
    local DEVICE="$1"
    printf 'Checking device %s...\n' "$DEVICE"
    deploy_python_run_remote "$DEVICE" "python3 -c 'import platform, sys, sysconfig, venv, ssl, zlib; assert sys.version_info[:2] >= (3, 12), \"CPython >= 3.12 is required\"; assert platform.python_implementation() == \"CPython\", \"CPython is required\"; assert not sysconfig.get_config_var(\"Py_GIL_DISABLED\"), \"Free-threaded CPython requires a different wheel ABI and is not supported\"; assert platform.system() == \"Linux\" and platform.machine() in (\"aarch64\", \"arm64\"), \"Linux ARM64 is required\"; name, version = platform.libc_ver(); assert name == \"glibc\" and tuple(map(int, version.split(\".\")[:2])) >= (2, 28), \"glibc >= 2.28 is required\"; print(sys.version); print(platform.machine(), name, version); print(\"__IMAGE_SEARCH_PYTHON__=\" + str(sys.version_info.major) + \".\" + str(sys.version_info.minor))'" \
        "Checking device Python/ARM64/glibc/venv compatibility"
}

deploy_python_download_wheels() {
    local WHEEL_DIR="$1"
    local REQUIREMENTS="$2"
    local PYTHON_VERSION="${3:-3.12}"
    local PYTHON_ABI="cp${PYTHON_VERSION//./}"

    printf 'Downloading ARM64 CPython %s dependencies on the PC...\n' "$PYTHON_VERSION"
    if ! python3 -m pip download --disable-pip-version-check --no-input \
        --only-binary=:all: --platform manylinux_2_28_aarch64 \
        --platform manylinux2014_aarch64 --implementation cp \
        --python-version "$PYTHON_VERSION" --abi "$PYTHON_ABI" --dest "$WHEEL_DIR" \
        -r "$REQUIREMENTS" 'pip>=25.3'; then
        deploy_python_error "Dependency download failed for '$REQUIREMENTS' into '$WHEEL_DIR'. Check PC pip, network access, and package availability for ARM64 Python $PYTHON_VERSION."
        return 1
    fi
    if ! compgen -G "$WHEEL_DIR/*.whl" >/dev/null; then
        deploy_python_error "Dependency download produced no wheel files in '$WHEEL_DIR'."
        return 1
    fi
}

deploy_python_prepare_wheels() {
    local WHEEL_DIR="$1"
    local REQUIREMENTS="$2"
    local TEMP_WHEELS="$3"
    local PYTHON_VERSION="${4:-3.12}"

    if [[ -n "$TEMP_WHEELS" ]]; then
        deploy_python_download_wheels "$WHEEL_DIR" "$REQUIREMENTS" "$PYTHON_VERSION" || return 1
    fi
    return 0
}

deploy_python_transfer_files() {
    local DEVICE="$1"
    local APP="$2"
    local CLIENT_DIR="$3"
    local WHEEL_DIR="$4"
    local REQUIREMENTS="$5"
    local IMAGES_DIR="${6:-$CLIENT_DIR/sample-images}"

    printf 'Creating application directories: %s\n' "$APP"
    deploy_python_run_remote "$DEVICE" "mkdir -p '$APP/src' '$APP/images' '$APP/wheels'" \
        "Creating application directories under '$APP'" || return 1

    printf 'Copying Python sources and configuration...\n'
    deploy_python_run_local "Source transfer '$CLIENT_DIR/src' to '$DEVICE:$APP/src' failed" \
        adb -s "$DEVICE" push "$CLIENT_DIR/src/." "$APP/src/" || return 1
    deploy_python_run_local "Requirements transfer to '$DEVICE:$APP/requirements.txt' failed" \
        adb -s "$DEVICE" push "$CLIENT_DIR/requirements.txt" "$APP/requirements.txt" || return 1
    if [[ "$REQUIREMENTS" != "$CLIENT_DIR/requirements.txt" ]]; then
        deploy_python_run_local "Requirements transfer '$REQUIREMENTS' to device '$DEVICE' failed" \
            adb -s "$DEVICE" push "$REQUIREMENTS" "$APP/${REQUIREMENTS##*/}" || return 1
    fi
    deploy_python_run_local "Configuration transfer to '$DEVICE:$APP/vector_store_client_config.json' failed" \
        adb -s "$DEVICE" push "$CLIENT_DIR/vector_store_client_config.json" \
        "$APP/vector_store_client_config.json" || return 1

    printf 'Copying images and source metadata from %s...\n' "$IMAGES_DIR"
    deploy_python_run_local "Image transfer '$IMAGES_DIR' to '$DEVICE:$APP/images' failed" \
        adb -s "$DEVICE" push "$IMAGES_DIR/." "$APP/images/" || return 1

    printf 'Copying Python dependency wheels...\n'
    deploy_python_run_local "Dependency-wheel transfer '$WHEEL_DIR' to '$DEVICE:$APP/wheels' failed" \
        adb -s "$DEVICE" push "$WHEEL_DIR/." "$APP/wheels/" || return 1
}

deploy_python_transfer_pip() {
    local DEVICE="$1"
    local APP="$2"
    local WHEEL_DIR="$3"
    local PYTHON_VERSION="${4:-3.12}"
    local TEMP_PIP
    local STATUS=0

    # Do not alter a supplied bundle. Fresh downloads already include pip.
    if compgen -G "$WHEEL_DIR/pip-*-py3-none-any.whl" >/dev/null; then
        return 0
    fi
    TEMP_PIP=$(mktemp -d /tmp/image-search-pip.XXXXXX) || return 1
    printf 'Downloading a pip bootstrap wheel on the PC...\n'
    if deploy_python_run_local "PC pip bootstrap download failed; include a compatible pip wheel in the supplied bundle for offline deployment" \
        python3 -m pip download --disable-pip-version-check --no-input \
        --only-binary=:all: --no-deps --python-version "$PYTHON_VERSION" \
        --dest "$TEMP_PIP" 'pip>=25.3' &&
        deploy_python_run_local "pip bootstrap transfer to '$DEVICE:$APP/wheels' failed" \
        adb -s "$DEVICE" push "$TEMP_PIP/." "$APP/wheels/"; then
        STATUS=0
    else
        STATUS=1
    fi
    deploy_python_cleanup "$TEMP_PIP" || STATUS=1
    return "$STATUS"
}

deploy_python_setup_venv() {
    local DEVICE="$1"
    local APP="$2"
    local REQUIREMENTS="$3"
    local PYTHON_VERSION="${4:-3.12}"

    printf 'Creating or reusing the device virtual environment...\n'
    deploy_python_run_remote "$DEVICE" "if [ -e '$APP/.venv' ]; then test -x '$APP/.venv/bin/python'; else python3 -m venv --without-pip '$APP/.venv'; fi" \
        "Creating/reusing virtual environment '$APP/.venv'" || return 1
    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' -c 'import sys, sysconfig; assert sys.prefix != sys.base_prefix, \"Not a virtual environment\"; expected = tuple(map(int, \"$PYTHON_VERSION\".split(\".\"))); assert sys.version_info[:2] == expected, \"Existing venv must use Python $PYTHON_VERSION; select a different application directory rather than deleting it\"; assert not sysconfig.get_config_var(\"Py_GIL_DISABLED\"), \"Free-threaded venv is not supported\"'" \
        "Validating virtual environment '$APP/.venv'" || return 1

    # Run pip from its wheel using the venv interpreter; ensurepip is unnecessary.
    deploy_python_run_remote "$DEVICE" "if '$APP/.venv/bin/python' -m pip --version >/dev/null 2>&1; then :; else '$APP/.venv/bin/python' -I -c 'import runpy, sys; from pathlib import Path; wheels = sorted(Path(\"$APP/wheels\").glob(\"pip-*-py3-none-any.whl\")); assert wheels, \"Missing pip bootstrap wheel: include a compatible pip wheel in the PC bundle\"; sys.path.insert(0, str(wheels[-1])); sys.argv = [\"pip\", \"install\", \"--disable-pip-version-check\", \"--no-input\", \"--no-index\", \"--no-cache-dir\", \"--no-deps\", str(wheels[-1])]; runpy.run_module(\"pip\", run_name=\"__main__\")'; fi" \
        "Bootstrapping pip offline into '$APP/.venv'" || return 1

    printf 'Installing the full client requirements offline...\n'
    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' -m pip install --disable-pip-version-check --no-input --no-index --no-cache-dir --only-binary=:all: --find-links '$APP/wheels' -r '$APP/${REQUIREMENTS##*/}'" \
        "Installing Python requirements from '$APP/${REQUIREMENTS##*/}' using '$APP/wheels'" || return 1
}

deploy_python_verify() {
    local DEVICE="$1"
    local APP="$2"

    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' -m pip check" \
        "Checking installed Python dependency consistency" || return 1
    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' -c 'import requests, pypdf, dotenv, pytest; from PIL import Image; print(\"requests\", requests.__version__, \"Pillow\", Image.__version__)'" \
        "Verifying installed Python package imports" || return 1
    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' '$APP/src/image_search.py' --help" \
        "Checking image-search CLI '$APP/src/image_search.py'" || return 1
    deploy_python_run_remote "$DEVICE" "'$APP/.venv/bin/python' -c 'from pathlib import Path; root = Path(\"$APP/images\"); count = sum(1 for p in root.rglob(\"*\") if p.is_file() and p.suffix.lower() in (\".png\", \".jpg\", \".jpeg\")); assert count > 0, \"No PNG/JPEG images deployed\"; print(\"PNG/JPEG images on device:\", count)'" \
        "Checking deployed images in '$APP/images'" || return 1
}

deploy_python_cleanup() {
    local TEMP_WHEELS="$1"

    # Only remove the temporary PC directory created by this invocation.
    if [[ -n "$TEMP_WHEELS" ]]; then
        deploy_python_run_local "Cleanup of temporary PC directory '$TEMP_WHEELS' failed" \
            rm -rf -- "$TEMP_WHEELS" || return 1
    fi
    return 0
}

deploy_python_summary() {
    local DEVICE="$1"
    local APP="$2"

    printf '\nPython deployment completed on %s.\n' "$DEVICE"
    printf 'Application: %s\nVirtual environment: %s/.venv\n' "$APP" "$APP"
    printf 'Existing device images and venv were not deleted; wheels were retained.\n'
    printf 'Matching source/image files and the configuration template are updated on reruns.\n'
    printf '\nStart vector-store and QAIServe separately, then run on the device:\n'
    printf "  '%s/.venv/bin/python' '%s/src/image_search.py' embed '%s/images' --store-id sample-images --timeout 300\n" "$APP" "$APP" "$APP"
    printf "  '%s/.venv/bin/python' '%s/src/image_search.py' query '%s/images' --store-id sample-images --query 'A photograph of a dog' --no-display\n" "$APP" "$APP" "$APP"
    printf 'Use a fresh store ID if image contents, indexed paths, or model weights changed.\n'
}

deploy_python_to_device() {
    local DEVICE="${1:-}"
    local APP="${2:-/data/local/tmp/image-search}"
    local SCRIPT_DIR
    local CLIENT_DIR
    local IMAGES_DIR
    local REQUIREMENTS
    local WHEEL_DIR
    local TEMP_WHEELS=""
    local STATUS=0
    local DEVICE_CHECK
    local PYTHON_VERSION
    local PYTHON_TAG

    if [[ "$DEVICE" == "--help" || "$DEVICE" == "-h" ]]; then
        deploy_python_usage
        return 0
    fi
    if [[ $# -gt 2 ]]; then
        deploy_python_error "Too many arguments: expected an optional device serial and device directory."
        deploy_python_usage >&2
        return 1
    fi
    if ! SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"; then
        deploy_python_error "Cannot resolve the script directory for '${BASH_SOURCE[0]}'."
        return 1
    fi
    DEVICE="${DEVICE:-${ADB_DEVICE:-}}"
    if [[ -z "$DEVICE" ]]; then
        DEVICE="$(deploy_python_config_device "$SCRIPT_DIR/deploy_config.json")" || return 1
    fi
    if [[ ! "$DEVICE" =~ ^[A-Za-z0-9_.:-]+$ || "$DEVICE" == -* ]]; then
        deploy_python_error "Invalid ADB device serial '$DEVICE'; check the argument, ADB_DEVICE, or deploy_config.json."
        return 1
    fi
    if [[ ! "$APP" =~ ^(/data/local/tmp|/tmp)/[A-Za-z0-9_-]+(/[A-Za-z0-9_-]+)*$ ]]; then
        deploy_python_error "Invalid device directory '$APP': use a dedicated directory under /data/local/tmp or /tmp (no spaces or '..')."
        return 1
    fi

    if [[ -d "$SCRIPT_DIR/src" ]]; then
        CLIENT_DIR="$SCRIPT_DIR"
    elif [[ -d "$SCRIPT_DIR/client/src" ]]; then
        CLIENT_DIR="$SCRIPT_DIR/client"
    else
        deploy_python_error "Place the script in the vector-store project or sharing-bundle root."
        return 1
    fi
    if ! command -v adb >/dev/null 2>&1; then
        deploy_python_error "Install Android platform-tools (adb) on the PC."
        return 1
    fi
    IMAGES_DIR="$(deploy_python_config_images "$SCRIPT_DIR/deploy_config.json" "$CLIENT_DIR")" || return 1
    deploy_python_validate_files "$CLIENT_DIR" "$IMAGES_DIR" || return 1
    if ! DEVICE_CHECK="$(deploy_python_check_device "$DEVICE")"; then
        printf '%s\n' "$DEVICE_CHECK"
        return 1
    fi
    printf '%s\n' "$DEVICE_CHECK"
    if [[ ! "$DEVICE_CHECK" =~ __IMAGE_SEARCH_PYTHON__=(3\.[0-9]+)($|[[:space:]]) ]]; then
        deploy_python_error "Device preflight did not report a valid Python version."
        return 1
    fi
    PYTHON_VERSION="${BASH_REMATCH[1]}"
    PYTHON_TAG="${PYTHON_VERSION//./}"

    REQUIREMENTS="$CLIENT_DIR/requirements.txt"
    if [[ -f "$CLIENT_DIR/requirements-arm64-python${PYTHON_TAG}.lock.txt" ]]; then
        REQUIREMENTS="$CLIENT_DIR/requirements-arm64-python${PYTHON_TAG}.lock.txt"
    fi
    WHEEL_DIR="$SCRIPT_DIR/wheels-arm64-python${PYTHON_TAG}"
    if ! compgen -G "$WHEEL_DIR/*.whl" >/dev/null; then
        WHEEL_DIR="$CLIENT_DIR/wheels-arm64-python${PYTHON_TAG}"
    fi
    if ! compgen -G "$WHEEL_DIR/*.whl" >/dev/null; then
        if ! command -v python3 >/dev/null 2>&1; then
            deploy_python_error "Python3/pip is needed on the PC to download wheels."
            return 1
        fi
        if ! TEMP_WHEELS="$(mktemp -d /tmp/image-search-wheels.XXXXXX)"; then
            deploy_python_error "Cannot create a temporary wheel directory in /tmp; check permissions and free space."
            return 1
        fi
        WHEEL_DIR="$TEMP_WHEELS"
    fi

    printf 'Using client sources: %s\n' "$CLIENT_DIR"
    printf 'Using PC image directory: %s\n' "$IMAGES_DIR"
    # Explicit propagation works even when the caller tests this function in
    # an if/|| expression; no reliance on shell-wide errexit settings.
    if deploy_python_prepare_wheels "$WHEEL_DIR" "$REQUIREMENTS" "$TEMP_WHEELS" "$PYTHON_VERSION" &&
        deploy_python_transfer_files "$DEVICE" "$APP" "$CLIENT_DIR" "$WHEEL_DIR" "$REQUIREMENTS" "$IMAGES_DIR" &&
        deploy_python_transfer_pip "$DEVICE" "$APP" "$WHEEL_DIR" "$PYTHON_VERSION" &&
        deploy_python_setup_venv "$DEVICE" "$APP" "$REQUIREMENTS" "$PYTHON_VERSION" &&
        deploy_python_verify "$DEVICE" "$APP"; then
        STATUS=0
    else
        STATUS=1
    fi

    deploy_python_cleanup "$TEMP_WHEELS" || STATUS=1
    if [[ "$STATUS" -ne 0 ]]; then
        deploy_python_error "Python deployment to '$DEVICE:$APP' did not complete; see the failure details above."
        return "$STATUS"
    fi
    deploy_python_summary "$DEVICE" "$APP"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    deploy_python_to_device "$@"
else
    echo "deploy_python_to_device"
fi
