# Deterministic native HID integration fixture

The two C test files are the deterministic host fixture and its ctypes
bridge used for the earlier HID qualification. They are test-only code;
the production runtime sources are compiled directly from this checkout.
No historical shared object or duplicate copy of the production runtime
is required. The fixture uses synthetic time, boot identity and guest
callbacks; it does not talk to a physical device.

From tools/linux_controller, on Linux with a C11 compiler and pthreads:

    native_dir=$(mktemp -d)
    ./build-native-tests.sh "$native_dir"
    "$native_dir/test_hid_dispatch_integration"
    HID_RUNTIME_LIBRARY="$native_dir/libhid_runtime_interop.so" python -m pytest

This exercises the keyboard-only native HID path and Python/C interop.
It does not replace combined keyboard/mouse hardware qualification or
ESP-IDF target builds. Do not copy the resulting executables or .so to Git.
