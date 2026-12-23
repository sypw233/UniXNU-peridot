// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the compiled board parser on the original and a simulated split GPT.
#define OPENSSL_SUPPRESS_DEPRECATED
#include <openssl/sha.h>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include "RootDiagnostics.h"
static UfsRootDiagnostics gRootDiagnostic;
constexpr unsigned kDataMax = 131072, kIOReturnSuccess = 0;
static uint8_t primary[6 * 4096], manifest[4096];
static uint64_t root;
static unsigned reads;
static int hostRead4k(unsigned lun, uint64_t lba, unsigned blocks, void *out) {
    assert(!lun && blocks);
    ++reads;
    if (lba == 1 || lba == 2) {
        assert(lba + blocks <= 6);
        memcpy(out, primary + 4096 * lba, blocks * 4096);
    } else {
        assert(root && lba == root && blocks == 1);
        memcpy(out, manifest, sizeof manifest);
    }
    return 0;
}
#include "PeridotLayout.h"
int main(int argc, char **argv) {
    assert(argc == 4);
    RootLayout layout{};
    const char *why = nullptr;
    auto load = [](const char *path, auto &buf) {
        std::ifstream file(path, std::ios::binary);
        assert(file.read(reinterpret_cast<char *>(buf), sizeof buf));
    };
    load(argv[1], primary);
    assert(!findRootLayout(&layout, &why) && reads == 2);
    assert(!strcmp(why, "selected partition absent"));
    load(argv[2], primary);
    load(argv[3], manifest);
    root = le64(primary + 8192 + 31 * 128 + 32);
    assert(root > le64(primary + 8192 + 30 * 128 + 40));
    assert(findRootLayout(&layout, &why) && reads == 5 && !layout.manifestStatus);
    assert(layout.windows == 2 && layout.objects == 2 && layout.userdataFirst == root);
    assert(!strcmp(layout.window[0].name, "OS") && !strcmp(layout.window[1].name, "SystemOS"));
    assert(!strcmp(layout.object[0].name, "OS.vroot") && !strcmp(layout.object[1].name, "SystemOS.vroot"));
    manifest[64] ^= 1;
    assert(findRootLayout(&layout, &why) && layout.manifestStatus == 3 && !layout.windows);
    puts("PASS: no Android fallback, separate unixnu OS/SystemOS and policy objects, rejected corrupt manifest");
}
