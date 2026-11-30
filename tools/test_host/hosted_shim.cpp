// Linked into every hosted program library (see xbuffer_test_host.h). No standard
// header on purpose: exit and _Exit below replace the C library's for this library
// only (hidden, so the program's own calls bind here and nothing else does).
#include "xbuffer_test_host.h"

namespace {
const xbuffer_test_host_api* host_api = nullptr;
}

extern "C" {

void xbuffer_hosted_install_new(const xbuffer_test_host_api* api);  // hosted_new_shim.cpp

__attribute__((visibility("default"))) void xbuffer_hosted_set_api(const xbuffer_test_host_api* api) {
    host_api = api;
    xbuffer_hosted_install_new(api);
}

__attribute__((visibility("hidden"), noreturn)) void exit(int code) {
    host_api->program_exit(code, 0);
    __builtin_unreachable();
}

__attribute__((visibility("hidden"), noreturn)) void _Exit(int code) {
    host_api->program_exit(code, 1);
    __builtin_unreachable();
}

}  // extern "C"
