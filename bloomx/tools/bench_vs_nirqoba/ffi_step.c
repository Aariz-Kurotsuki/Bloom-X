/* Tiny opaque C helper for the FFI benchmark: one libcall per iteration. */
long ffi_step(long a, long b) {
    return (a * 131 + b) % 1000000007;
}
