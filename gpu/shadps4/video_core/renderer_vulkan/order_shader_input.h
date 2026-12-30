// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "video_core/renderer_vulkan/order_compile_diagnostics.h"

#include <cstddef>
#include <span>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#endif

namespace Vulkan::CompileDiagnostics {
#ifdef _WIN32
// Fingerprint the bounded compiler input before translation. No guest addresses,
// register contents, descriptors or shader code leave the compiler.
inline bool InputDigest(std::span<const std::byte> bytes, char (&hex)[65]) {
    if (bytes.empty() || bytes.size() > 0xfffffc) return false;
    BCRYPT_ALG_HANDLE algorithm{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
        return false;
    }
    BCRYPT_HASH_HANDLE hash{};
    unsigned char digest[32]{};
    const bool ok =
        BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0 &&
        BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<std::byte*>(bytes.data())),
                       static_cast<ULONG>(bytes.size()), 0) >= 0 &&
        BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!ok) return false;
    constexpr char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        hex[2 * i] = digits[digest[i] >> 4];
        hex[2 * i + 1] = digits[digest[i] & 15];
    }
    hex[64] = 0;
    return true;
}
#endif

inline void ShaderInput(const char* stage, unsigned long long program,
                        std::span<const unsigned int> code) {
#ifdef _WIN32
    if (!Enabled()) return;
    char hex[65]{};
    const bool ok = InputDigest(std::as_bytes(code), hex);
    char record[192];
    const int n = std::snprintf(record, sizeof(record),
        "\nShader input: stage=%s hash=%016llx bytes=%zu sha256=%s\n",
        stage, program, code.size_bytes(), ok ? hex : "unavailable");
    if (n > 0 && static_cast<size_t>(n) < sizeof(record)) WriteRecord(record, n);
#else
    (void)stage;
    (void)program;
    (void)code;
#endif
}
} // namespace Vulkan::CompileDiagnostics

