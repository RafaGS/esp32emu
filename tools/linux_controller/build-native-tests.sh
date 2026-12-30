#!/usr/bin/env bash
# Build the deterministic host integration fixture against this checkout.
# Requires a Linux C11 compiler, libc development files and pthreads.
set -Eeuo pipefail
[[ $# == 1 ]] || { echo "Usage: $0 EXISTING_EMPTY_OUTPUT_DIRECTORY" >&2; exit 2; }
out=$(realpath -e -- "$1")
[[ -d "$out" && -z "$(find "$out" -mindepth 1 -maxdepth 1 -print -quit)" ]] || {
    echo 'Use a fresh empty output directory (mktemp -d).' >&2; exit 2;
}
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
d=$(cd "$here/../../components/emu" && pwd -P)
n="$here/tests/native"
compiler="${CC:-cc}"
flags=(-std=c11 -O2 -Wall -Wextra -Werror -pedantic -pthread -I"$d" -I"$d/include")
# The current runtime supports the keyboard-only host mode when combined
# staging is disabled. Firmware-level combined and identity paths have
# separate tests; this library exercises the existing Python/C HID suite.
flags+=(-DCONFIG_EMU_HID_COMBINED_STAGING=0)
names=(hid_manager hid_adapter hid_boot_id hid_boot_identity hid_dispatch
       hid_physical hid_protocol hid_requester hid_runtime hid_mouse_ingress
       hid_ble_mouse_bridge hid_ble_keyboard_bridge hid_touchpad_bridge hid_bundle
       console_framing console_policy hid_mouse_owner hid_mouse_protocol hid_mouse_session)
sources=()
for name in "${names[@]}"; do sources+=("$d/$name.c"); done
"$compiler" "${flags[@]}" "${sources[@]}" "$n/test_hid_dispatch_integration.c" -o "$out/test_hid_dispatch_integration"
"$compiler" "${flags[@]}" -fPIC -shared -Wl,-z,defs "${sources[@]}" "$n/runtime_bridge.c" -o "$out/libhid_runtime_interop.so"
echo "NATIVE_TEST_EXECUTABLE=$out/test_hid_dispatch_integration"
echo "HID_RUNTIME_LIBRARY=$out/libhid_runtime_interop.so"
