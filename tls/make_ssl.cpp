#include "common/tls/make_ssl.h"

#include <algorithm>
#include <span>
#include <vector>

#include <brotli/decode.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#include "common/socket_address.h"

#include <iterator>

#ifdef OPENSSL_IS_BORINGSSL
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <zlib.h>
#include <zstd.h>
#else
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#endif

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
namespace ag::tls {

namespace {

// Chrome Canary currently sends the same ClientHello as Chrome stable (captured November 2026),
// so both profiles share every trait. Keep them apart here if a new Canary capture differs.
bool is_chrome_profile(TlsClientProfile p) {
    return p == TlsClientProfile::CHROME || p == TlsClientProfile::CHROME_CANARY;
}

bool is_browser_profile(TlsClientProfile p) {
    return is_chrome_profile(p) || p == TlsClientProfile::SAFARI || p == TlsClientProfile::FIREFOX;
}

#ifdef OPENSSL_IS_BORINGSSL

// BoringSSL advertises TLS 1.3 suites separately. JA4 sorts cipher IDs, but JA3 preserves their wire order.
const char *cipher_list_for(TlsClientProfile profile) {
    // clang-format off
    // Enumerated explicitly (rather than an "ALL:!…" filter) so the fingerprint stays
    // stable when the BoringSSL cipher table grows — e.g. the OpenSSL-imitation patch
    // adds legacy DHE/CBC-SHA256 suites that an "ALL" expansion would wrongly sweep in.
    static const char *const CHROME =
            "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
            "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
            "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
            "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES256-SHA:"
            "AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA:AES256-SHA";
    static const char *const SAFARI =
            "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-ECDSA-CHACHA20-POLY1305:"
            "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-CHACHA20-POLY1305:"
            "ECDHE-ECDSA-AES256-SHA:ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES256-SHA:ECDHE-RSA-AES128-SHA:"
            "AES256-GCM-SHA384:AES128-GCM-SHA256:AES256-SHA:AES128-SHA:"
            "ECDHE-ECDSA-DES-CBC3-SHA:ECDHE-RSA-DES-CBC3-SHA:DES-CBC3-SHA";
    // NSS order, captured from Firefox 159.0.1. Note the quirk: the ECDSA/RSA pairs interleave per
    // algorithm rather than listing all ECDSA first. Firefox 159 no longer offers the
    // ECDHE-ECDSA-AES128/256-SHA suites.
    static const char *const FIREFOX =
            "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:"
            "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
            "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:"
            "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES256-SHA:"
            "AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA:AES256-SHA";
    // OkHttp 5.3.0 on Android 16 omits TLS_RSA_WITH_3DES_EDE_CBC_SHA.
    static const char *const OKHTTP =
            "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:"
            "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:"
            "ECDHE-RSA-AES128-SHA:ECDHE-RSA-AES256-SHA:AES128-GCM-SHA256:AES256-GCM-SHA384:"
            "AES128-SHA:AES256-SHA";
    // Pinned to OpenSSL 3.x — update alongside OPENSSL_SIGALGS if the reference changes.
    static const char *const OPENSSL =
            "ECDHE-ECDSA-AES256-GCM-SHA384:ECDHE-RSA-AES256-GCM-SHA384:DHE-RSA-AES256-GCM-SHA384:"
            "ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:DHE-RSA-CHACHA20-POLY1305:"
            "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:DHE-RSA-AES128-GCM-SHA256:"
            "ECDHE-ECDSA-AES256-SHA384:ECDHE-RSA-AES256-SHA384:DHE-RSA-AES256-SHA256:"
            "ECDHE-ECDSA-AES128-SHA256:ECDHE-RSA-AES128-SHA256:DHE-RSA-AES128-SHA256:"
            "ECDHE-ECDSA-AES256-SHA:ECDHE-RSA-AES256-SHA:DHE-RSA-AES256-SHA:"
            "ECDHE-ECDSA-AES128-SHA:ECDHE-RSA-AES128-SHA:DHE-RSA-AES128-SHA:"
            "AES256-GCM-SHA384:AES128-GCM-SHA256:AES256-SHA256:AES128-SHA256:AES256-SHA:AES128-SHA";
    // clang-format on
    switch (profile) {
    case TlsClientProfile::SAFARI:
        return SAFARI;
    case TlsClientProfile::FIREFOX:
        return FIREFOX;
    case TlsClientProfile::OKHTTP:
        return OKHTTP;
    case TlsClientProfile::OPENSSL_DEFAULT:
        return OPENSSL;
    case TlsClientProfile::CHROME:
    case TlsClientProfile::CHROME_CANARY:
    case TlsClientProfile::BORINGSSL_DEFAULT:
        break;
    }
    return CHROME;
}

// Per-profile supported groups.
std::pair<const uint16_t *, size_t> groups_for(TlsClientProfile profile) {
    static constexpr uint16_t CHROME[] = {
            SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1};
    static constexpr uint16_t SAFARI[] = {
            SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1,
            SSL_GROUP_SECP521R1};
    static constexpr uint16_t FIREFOX[] = {
            SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1,
            SSL_GROUP_SECP521R1};
    static constexpr uint16_t OKHTTP[] = {SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1};
    // Approximates OpenSSL's supported_groups. OpenSSL also advertises x448,
    // which BoringSSL does not implement; supported_groups is not part of JA4,
    // so this only affects byte-exact / JA3 matching.
    static constexpr uint16_t OPENSSL[] = {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519,
            SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1, SSL_GROUP_SECP521R1, SSL_GROUP_FFDHE2048,
            SSL_GROUP_FFDHE3072};
    switch (profile) {
    case TlsClientProfile::SAFARI:
        return {SAFARI, std::size(SAFARI)};
    case TlsClientProfile::FIREFOX:
        return {FIREFOX, std::size(FIREFOX)};
    case TlsClientProfile::OKHTTP:
        return {OKHTTP, std::size(OKHTTP)};
    case TlsClientProfile::OPENSSL_DEFAULT:
        return {OPENSSL, std::size(OPENSSL)};
    case TlsClientProfile::CHROME:
    case TlsClientProfile::CHROME_CANARY:
    case TlsClientProfile::BORINGSSL_DEFAULT:
        break;
    }
    return {CHROME, std::size(CHROME)};
}

// Per-profile signature algorithms. Order is significant for JA4 (kept verbatim).
std::pair<const uint16_t *, size_t> sigalgs_for(TlsClientProfile profile) {
    // Chrome 150 prepended the ML-DSA codepoints; later versions left the list alone, so both
    // Chrome profiles share it. Both also prepend a GREASE value (see make_ssl).
    static constexpr uint16_t CHROME[] = {0x0904, 0x0905, 0x0906, // ML-DSA (mldsa44, mldsa65, mldsa87)
            SSL_SIGN_ECDSA_SECP256R1_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PKCS1_SHA256,
            SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA384, SSL_SIGN_RSA_PKCS1_SHA384,
            SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PKCS1_SHA512};
    // Safari repeats rsa_pss_rsae_sha384 verbatim.
    static constexpr uint16_t SAFARI[] = {SSL_SIGN_ECDSA_SECP256R1_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA256,
            SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA384,
            SSL_SIGN_RSA_PSS_RSAE_SHA384, SSL_SIGN_RSA_PKCS1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA512,
            SSL_SIGN_RSA_PKCS1_SHA512, SSL_SIGN_RSA_PKCS1_SHA1};
    static constexpr uint16_t FIREFOX[] = {SSL_SIGN_ECDSA_SECP256R1_SHA256, SSL_SIGN_ECDSA_SECP384R1_SHA384,
            SSL_SIGN_ECDSA_SECP521R1_SHA512, SSL_SIGN_RSA_PSS_RSAE_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA384,
            SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_RSA_PKCS1_SHA384,
            SSL_SIGN_RSA_PKCS1_SHA512, SSL_SIGN_ECDSA_SHA1, SSL_SIGN_RSA_PKCS1_SHA1};
    static constexpr uint16_t OKHTTP[] = {SSL_SIGN_ECDSA_SECP256R1_SHA256, SSL_SIGN_RSA_PSS_RSAE_SHA256,
            SSL_SIGN_RSA_PKCS1_SHA256, SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA384,
            SSL_SIGN_RSA_PKCS1_SHA384, SSL_SIGN_RSA_PSS_RSAE_SHA512, SSL_SIGN_RSA_PKCS1_SHA512,
            SSL_SIGN_RSA_PKCS1_SHA1};
    switch (profile) {
    case TlsClientProfile::SAFARI:
        return {SAFARI, std::size(SAFARI)};
    case TlsClientProfile::FIREFOX:
        return {FIREFOX, std::size(FIREFOX)};
    case TlsClientProfile::OKHTTP:
        return {OKHTTP, std::size(OKHTTP)};
    case TlsClientProfile::CHROME:
    case TlsClientProfile::CHROME_CANARY:
    case TlsClientProfile::BORINGSSL_DEFAULT:
    // OPENSSL uses OPENSSL_SIGALGS via SSL_set_raw_verify_algorithm_prefs, not
    // this table; handled here only for switch exhaustiveness.
    case TlsClientProfile::OPENSSL_DEFAULT:
        break;
    }
    return {CHROME, std::size(CHROME)};
}

// Per-profile ClientHello extension order. Every non-Chrome profile pins an
// explicit order; the listed extension types are emitted first in this exact
// sequence and BoringSSL's random permutation is skipped (see the
// extension_order patch). Chrome deliberately permutes instead. Pinning is
// required because this BoringSSL's kExtensions table order was reordered by the
// imitation patches and matches none of the reference clients (in particular it
// moved key_share/supported_versions ahead of signature_algorithms). Extension
// types a profile does not actually send are ignored, so the list is safe to
// apply verbatim. Profiles without a pinned order return {nullptr, 0}.
std::pair<const uint16_t *, size_t> extension_order_for(TlsClientProfile profile) {
    // Real Safari ClientHello order. Matches the wreq Safari profile, which
    // emits btls's default (pristine-upstream) BoringSSL extension order.
    static constexpr uint16_t SAFARI[] = {
            TLSEXT_TYPE_server_name,
            TLSEXT_TYPE_extended_master_secret,
            TLSEXT_TYPE_renegotiate,
            TLSEXT_TYPE_supported_groups,
            TLSEXT_TYPE_ec_point_formats,
            TLSEXT_TYPE_application_layer_protocol_negotiation,
            TLSEXT_TYPE_status_request,
            TLSEXT_TYPE_signature_algorithms,
            TLSEXT_TYPE_certificate_timestamp,
            TLSEXT_TYPE_key_share,
            TLSEXT_TYPE_psk_key_exchange_modes,
            TLSEXT_TYPE_supported_versions,
            TLSEXT_TYPE_cert_compression,
    };
    // Firefox ClientHello order, verbatim from wreq-util's
    // EXTENSION_PERMUTATION_INDICES.
    static constexpr uint16_t FIREFOX[] = {
            TLSEXT_TYPE_server_name,
            TLSEXT_TYPE_extended_master_secret,
            TLSEXT_TYPE_renegotiate,
            TLSEXT_TYPE_supported_groups,
            TLSEXT_TYPE_ec_point_formats,
            TLSEXT_TYPE_session_ticket,
            TLSEXT_TYPE_application_layer_protocol_negotiation,
            TLSEXT_TYPE_status_request,
            TLSEXT_TYPE_delegated_credential,
            TLSEXT_TYPE_certificate_timestamp,
            TLSEXT_TYPE_key_share,
            TLSEXT_TYPE_supported_versions,
            TLSEXT_TYPE_signature_algorithms,
            TLSEXT_TYPE_psk_key_exchange_modes,
            TLSEXT_TYPE_record_size_limit,
            TLSEXT_TYPE_cert_compression,
            TLSEXT_TYPE_encrypted_client_hello,
    };
    // OkHttp 5.3.0 on Android 16 uses a fixed extension order.
    static constexpr uint16_t OKHTTP[] = {
            TLSEXT_TYPE_server_name,
            TLSEXT_TYPE_extended_master_secret,
            TLSEXT_TYPE_renegotiate,
            TLSEXT_TYPE_supported_groups,
            TLSEXT_TYPE_ec_point_formats,
            TLSEXT_TYPE_session_ticket,
            TLSEXT_TYPE_application_layer_protocol_negotiation,
            TLSEXT_TYPE_status_request,
            TLSEXT_TYPE_signature_algorithms,
            TLSEXT_TYPE_key_share,
            TLSEXT_TYPE_psk_key_exchange_modes,
            TLSEXT_TYPE_supported_versions,
    };
    // `openssl s_client` order, captured from OpenSSL 3.6 (matches the OPENSSL
    // reference). OpenSSL uses its own extension order, unrelated to BoringSSL's.
    static constexpr uint16_t OPENSSL[] = {
            TLSEXT_TYPE_renegotiate,
            TLSEXT_TYPE_server_name,
            TLSEXT_TYPE_ec_point_formats,
            TLSEXT_TYPE_supported_groups,
            TLSEXT_TYPE_session_ticket,
            TLSEXT_TYPE_encrypt_then_mac,
            TLSEXT_TYPE_extended_master_secret,
            TLSEXT_TYPE_signature_algorithms,
            TLSEXT_TYPE_supported_versions,
            TLSEXT_TYPE_psk_key_exchange_modes,
            TLSEXT_TYPE_key_share,
    };
    switch (profile) {
    case TlsClientProfile::SAFARI:
        return {SAFARI, std::size(SAFARI)};
    case TlsClientProfile::FIREFOX:
        return {FIREFOX, std::size(FIREFOX)};
    case TlsClientProfile::OKHTTP:
        return {OKHTTP, std::size(OKHTTP)};
    case TlsClientProfile::OPENSSL_DEFAULT:
        return {OPENSSL, std::size(OPENSSL)};
    case TlsClientProfile::CHROME:
    case TlsClientProfile::CHROME_CANARY:
    case TlsClientProfile::BORINGSSL_DEFAULT:
        break;
    }
    return {nullptr, 0};
}

// OpenSSL `s_client` default signature_algorithms, verbatim and in order, so
// the JA4_c signature-algorithm component matches. Many of these codepoints
// (ML-DSA 0x0904-0906, brainpool 0x081a-081c, rsa_pss_pss 0x0809-080b, ed448
// 0x0808, and legacy SHA-224/DSA) are unknown to BoringSSL; they are advertised
// but never selected. Pinned to OpenSSL 3.x — update alongside the OPENSSL
// cipher list if the reference OpenSSL version changes.
constexpr uint16_t OPENSSL_SIGALGS[] = {
        0x0905, 0x0906, 0x0904, // ML-DSA (mldsa65, mldsa87, mldsa44)
        0x0403, 0x0503, 0x0603, // ecdsa_secp256r1/384r1/521r1
        0x0807, 0x0808,         // ed25519, ed448
        0x081a, 0x081b, 0x081c, // ecdsa_brainpoolP256r1/384r1/512r1_tls13
        0x0809, 0x080a, 0x080b, // rsa_pss_pss_sha256/384/512
        0x0804, 0x0805, 0x0806, // rsa_pss_rsae_sha256/384/512
        0x0401, 0x0501, 0x0601, // rsa_pkcs1_sha256/384/512
        0x0303, 0x0301, 0x0302, // ecdsa_sha224, rsa_pkcs1_sha224, dsa_sha224
        0x0402, 0x0502, 0x0602, // dsa_sha256/384/512
};

// Trust anchor IDs (draft-ietf-tls-trust-anchor-ids) that Chrome requests in the `trust_anchors`
// ClientHello extension, in wire format (each ID 8-bit-length-prefixed) and in Chrome's order.
// Captured from a Chrome stable ClientHello in November 2026. Chrome sends the same list to
// every host, not only to hosts with a DNS hint. Each ID is a relative OID; it is shown in the
// comment. Update the list when a new Chrome capture shows a different one.
constexpr uint8_t CHROME_TRUST_ANCHOR_IDS[] = {
        // clang-format off
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x01,                   // 44947.2.1
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x06,                   // 44947.2.6
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x0d,                   // 44947.2.13
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x0e,                   // 44947.2.14
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x0f,                   // 44947.2.15
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x12,                   // 44947.2.18
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x13,                   // 44947.2.19
        0x05, 0x82, 0xdf, 0x13, 0x02, 0x14,                   // 44947.2.20
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x07, // 52580.200109.1.7
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x08, // 52580.200109.1.8
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x09, // 52580.200109.1.9
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x0a, // 52580.200109.1.10
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x0b, // 52580.200109.1.11
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x0c, // 52580.200109.1.12
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x0d, // 52580.200109.1.13
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x12, // 52580.200109.1.18
        0x08, 0x83, 0x9a, 0x64, 0x8c, 0x9b, 0x2d, 0x01, 0x13, // 52580.200109.1.19
        0x04, 0xd6, 0x79, 0x09, 0x01,                         // 11129.9.1
        0x04, 0xd6, 0x79, 0x09, 0x04,                         // 11129.9.4
        0x04, 0xd6, 0x79, 0x09, 0x05,                         // 11129.9.5
        0x04, 0xd6, 0x79, 0x09, 0x06,                         // 11129.9.6
        0x04, 0xd6, 0x79, 0x09, 0x07,                         // 11129.9.7
        0x04, 0xd6, 0x79, 0x09, 0x08,                         // 11129.9.8
        0x04, 0xd6, 0x79, 0x09, 0x0a,                         // 11129.9.10
        0x04, 0xd6, 0x79, 0x09, 0x0b,                         // 11129.9.11
        0x04, 0xd6, 0x79, 0x09, 0x0c,                         // 11129.9.12
        0x04, 0xd6, 0x79, 0x09, 0x0d,                         // 11129.9.13
        0x04, 0xd6, 0x79, 0x09, 0x0f,                         // 11129.9.15
        // clang-format on
};

#endif // OPENSSL_IS_BORINGSSL

} // namespace

#ifdef OPENSSL_IS_BORINGSSL
// RFC 8879. The pinned BoringSSL only defines constants for zlib and Brotli.
constexpr uint16_t CERT_COMPRESSION_ZSTD = 3;

template <uint16_t ALGORITHM>
static int decompress_cert(SSL *, CRYPTO_BUFFER **out, size_t output_size, const uint8_t *in, size_t compressed_size) {
    uint8_t *data;
    bssl::UniquePtr<CRYPTO_BUFFER> buffer(CRYPTO_BUFFER_alloc(&data, output_size));
    if (!buffer) {
        return 0;
    }

    if constexpr (ALGORITHM == TLSEXT_cert_compression_zlib) {
        // Both lengths are bounded by the 24-bit TLS handshake length.
        uLongf size = (uLongf) output_size;
        uLong consumed = (uLong) compressed_size;
        if (uncompress2(data, &size, in, &consumed) != Z_OK || size != output_size || consumed != compressed_size) {
            return 0;
        }
    } else if constexpr (ALGORITHM == TLSEXT_cert_compression_brotli) {
        size_t size = output_size;
        if (BrotliDecoderDecompress(compressed_size, in, &size, data) != BROTLI_DECODER_RESULT_SUCCESS
                || size != output_size) {
            return 0;
        }
    } else {
        static_assert(ALGORITHM == CERT_COMPRESSION_ZSTD);
        size_t size = ZSTD_decompress(data, output_size, in, compressed_size);
        if (ZSTD_isError(size) || size != output_size) {
            return 0;
        }
    }

    *out = buffer.release();
    return 1;
}

template <uint16_t ALGORITHM>
static bool add_cert_compression(SSL_CTX *ctx) {
    return SSL_CTX_add_cert_compression_alg(ctx, ALGORITHM, nullptr, decompress_cert<ALGORITHM>) == 1;
}

// BoringSSL serializes the algorithms in registration order.
static bool configure_cert_compression(SSL_CTX *ctx, TlsClientProfile profile) {
    if (is_chrome_profile(profile)) {
        return add_cert_compression<TLSEXT_cert_compression_brotli>(ctx);
    }
    if (profile == TlsClientProfile::SAFARI) {
        return add_cert_compression<TLSEXT_cert_compression_zlib>(ctx);
    }
    if (profile == TlsClientProfile::FIREFOX) {
        return add_cert_compression<TLSEXT_cert_compression_zlib>(ctx)
                && add_cert_compression<TLSEXT_cert_compression_brotli>(ctx)
                && add_cert_compression<CERT_COMPRESSION_ZSTD>(ctx);
    }
    return true;
}

#endif // OPENSSL_IS_BORINGSSL

std::variant<SslPtr, std::string> make_ssl(const SslInitParameters &params) {
    TlsClientProfile profile = params.profile;
    bool quic = params.protocol == SslProtocol::NGTCP2;
    bool browser = is_browser_profile(profile);

    UniquePtr<SSL_CTX, &SSL_CTX_free> ctx{SSL_CTX_new(TLS_client_method())};
    if (ctx == nullptr) {
        return "Failed to create SSL_CTX";
    }

    if (params.verify_callback != nullptr && params.verify_arg != nullptr) {
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
        SSL_CTX_set_cert_verify_callback(ctx.get(), params.verify_callback, params.verify_arg);
    }
    if (0 != SSL_CTX_set_alpn_protos(ctx.get(), params.alpn_protos.data(), params.alpn_protos.size())) {
        return "Failed to set ALPN protocols";
    }

    // Session resumption persistence is owned by the caller.
    if (params.new_session_cb != nullptr) {
        SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_CLIENT);
        SSL_CTX_sess_set_new_cb(ctx.get(), params.new_session_cb);
    }

// Mimic a browser's ClientHello if we are using BoringSSL.
#ifdef OPENSSL_IS_BORINGSSL
    if (!configure_cert_compression(ctx.get(), profile)) {
        return "Failed to add certificate compression algorithm";
    }

    // Chrome permutes ClientHello extensions; the other profiles keep a fixed order.
    SSL_CTX_set_permute_extensions(ctx.get(), is_chrome_profile(profile));

    // Firefox sends ECH GREASE but no RFC 8701 values in its TCP ClientHello.
    if (!quic && (is_chrome_profile(profile) || profile == TlsClientProfile::SAFARI)) {
        SSL_CTX_set_grease_enabled(ctx.get(), 1);
    }
#endif // OPENSSL_IS_BORINGSSL

#ifdef OPENSSL_IS_BORINGSSL
    if (quic && 0 != ngtcp2_crypto_boringssl_configure_client_context(ctx.get())) {
        return "Couldn't configure SSL object for QUIC";
    }
#endif

    SslPtr ssl{SSL_new(ctx.get())};
    if (ssl == nullptr) {
        return "Failed to create SSL";
    }
#ifndef OPENSSL_IS_BORINGSSL
    // The ossl backend configures the SSL object, not the SSL_CTX.
    if (quic && 0 != ngtcp2_crypto_ossl_configure_client_session(ssl.get())) {
        return "Couldn't configure SSL object for QUIC";
    }
#endif
    if (params.sni != nullptr && !SocketAddress{params.sni}.valid()) {
        if (0 == SSL_set_tlsext_host_name(ssl.get(), params.sni)) {
            return "Failed to set SNI";
        }
    }

#ifdef SSL_set_user_data
    if (!params.endpoint_data.empty()) {
        SSL_set_user_data(ssl.get(), params.endpoint_data.data(), params.endpoint_data.size());
    }
#endif

#ifdef SSL_set_custom_client_random
    if (!params.tls_client_random.empty()) {
        std::vector<uint8_t> client_random_data(
                params.tls_client_random.begin(), params.tls_client_random.end());
        std::vector<uint8_t> mask_data(client_random_data.size(), 0xff);

        const size_t mask_size = std::min<size_t>(params.tls_client_random_mask.size(), mask_data.size());
        if (mask_size > 0) {
            std::copy_n(params.tls_client_random_mask.data(), mask_size, mask_data.begin());
        }

        // Generate random bytes for the parts not covered by the mask.
        std::vector<uint8_t> rand_bytes(mask_size);
        if (mask_size > 0 && 1 != RAND_bytes(rand_bytes.data(), mask_size)) {
            return "Failed to generate random bytes for SSL";
        }
        for (size_t i = 0; i < mask_size; ++i) {
            client_random_data[i] = (client_random_data[i] & mask_data[i]) | (rand_bytes[i] & ~mask_data[i]);
        }

        SSL_set_custom_client_random(ssl.get(), client_random_data.data(), client_random_data.size());
    }
#endif

// Mimic a browser's ClientHello if we are using BoringSSL.
//
// BORINGSSL_DEFAULT is deliberately left alone: it inherits BoringSSL's own ClientHello, so its
// fingerprint tracks the library version rather than anything we picked. Note that as of
// boring-2026-05-08 that means BORINGSSL_DEFAULT does *not* advertise ML-DSA, even though the
// library can verify it: upstream added the ML-DSA codepoints to `kSignSignatureAlgorithms` (what
// it will sign with) but not to `kVerifySignatureAlgorithms` (what a client advertises for the
// server's certificate). Chrome overrides the same list explicitly, which is why the CHROME profile
// below carries them and this one does not. When a future BoringSSL bump adds ML-DSA to the verify
// list, BORINGSSL_DEFAULT picks it up on its own and the expected JA4 in `MakeSsl.Ja4Profiles`
// needs re-recording — that change is expected, not a regression.
#ifdef OPENSSL_IS_BORINGSSL
    if (profile != TlsClientProfile::BORINGSSL_DEFAULT) {
        // Keep QUIC on its existing TLS 1.3 defaults.
        if (!quic) {
            static constexpr uint16_t FIREFOX_ORDER[] = {
                    SSL_CIPHER_AES_128_GCM_SHA256, SSL_CIPHER_CHACHA20_POLY1305_SHA256, SSL_CIPHER_AES_256_GCM_SHA384};
            static constexpr uint16_t SAFARI_ORDER[] = {
                    SSL_CIPHER_AES_256_GCM_SHA384, SSL_CIPHER_CHACHA20_POLY1305_SHA256, SSL_CIPHER_AES_128_GCM_SHA256};
            static constexpr uint16_t OKHTTP_ORDER[] = {
                    SSL_CIPHER_AES_128_GCM_SHA256, SSL_CIPHER_AES_256_GCM_SHA384, SSL_CIPHER_CHACHA20_POLY1305_SHA256};
            std::span<const uint16_t> order;
            if (profile == TlsClientProfile::FIREFOX) {
                order = FIREFOX_ORDER;
            } else if (profile == TlsClientProfile::SAFARI) {
                order = SAFARI_ORDER;
            } else if (profile == TlsClientProfile::OKHTTP) {
                order = OKHTTP_ORDER;
            }
            if (!order.empty() && !SSL_set_tls13_cipher_order(ssl.get(), order.data(), order.size())) {
                return "Failed to set TLS 1.3 cipher order";
            }
        }

        // ECH GREASE: sent by Chrome and Firefox.
        if (is_chrome_profile(profile) || profile == TlsClientProfile::FIREFOX) {
            SSL_set_enable_ech_grease(ssl.get(), 1);
            // Firefox 162 pads the synthetic inner hello to 224 bytes for typical hostnames.
            // NSS randomly advertises AES-128-GCM or ChaCha20-Poly1305 in the dummy ECH extension.
            if (!quic && profile == TlsClientProfile::FIREFOX
                    && !SSL_set_ech_grease_options(ssl.get(), 224, /*random_aead=*/1)) {
                return "Failed to set ECH GREASE options";
            }
        }

        // ALPS (application settings): only Chrome sends it.
        if (is_chrome_profile(profile)) {
            const char *alps = quic ? "h3" : "h2";
            if (1 != SSL_add_application_settings(ssl.get(), (const uint8_t *) alps, 2, nullptr, 0)) {
                return "Failed to add ALPS extension";
            }
            SSL_set_alps_use_new_codepoint(ssl.get(), 1);
        }

        if (is_chrome_profile(profile)) {
            // A GREASE value at the head of signature_algorithms. This affects neither JA4 (which
            // strips GREASE before hashing) nor JA3 (which does not cover signature algorithms at
            // all) — only the raw bytes. It is still worth sending: implementations that hash
            // GREASE instead of stripping it (tshark, for example) derive a different JA4_c from
            // every Chrome handshake, so a client omitting it would stand out by hashing to
            // one stable value under those tools.
            SSL_set_grease_sigalgs_enabled(ssl.get(), 1);
            // `trust_anchors` (0xca34) with Chrome's fixed list of trust anchor IDs. It is part of
            // the JA4_c extension hash. Advertise-only: `make_ssl` does not implement the retry
            // flow of the draft, and certificate verification is not affected.
            if (!SSL_set1_requested_trust_anchors(
                        ssl.get(), CHROME_TRUST_ANCHOR_IDS, std::size(CHROME_TRUST_ANCHOR_IDS))) {
                return "Failed to set trust anchors";
            }
        }

        // Safari does not advertise the session_ticket extension.
        if (profile == TlsClientProfile::SAFARI) {
            SSL_set_options(ssl.get(), SSL_OP_NO_TICKET);
        }

        // OpenSSL advertises the (empty) encrypt_then_mac extension (RFC 7366).
        if (profile == TlsClientProfile::OPENSSL_DEFAULT) {
            SSL_set_encrypt_then_mac(ssl.get(), 1);
        }

        if (!SSL_set_strict_cipher_list(ssl.get(), cipher_list_for(profile))) {
            return "Failed to set strict cipher list";
        }

        if (!SSL_set_min_proto_version(ssl.get(), TLS1_2_VERSION)
                || !SSL_set_max_proto_version(ssl.get(), TLS1_3_VERSION)) {
            return "Failed to set SSL versions";
        }

        // The post-quantum toggle only gates the default Chrome group list; the other profiles
        // always advertise their fixed group list.
        if (!is_chrome_profile(profile) || params.post_quantum) {
            auto [groups, groups_len] = groups_for(profile);
            if (!SSL_set1_group_ids(ssl.get(), groups, groups_len)) {
                return "Failed to set groups";
            }
        }

        // Firefox-specific traits: record_size_limit (RFC 8449), delegated_credentials (RFC 9345)
        // and an explicit key_share list. FIREFOX_KEY_SHARES must stay a subsequence of
        // groups_for(FIREFOX), in the same order, because BoringSSL only builds shares for
        // advertised groups.
        if (profile == TlsClientProfile::FIREFOX) {
            SSL_set_record_size_limit(ssl.get(), 0x4001);
            static constexpr uint16_t FIREFOX_DC_SIGALGS[] = {SSL_SIGN_ECDSA_SECP256R1_SHA256,
                    SSL_SIGN_ECDSA_SECP384R1_SHA384, SSL_SIGN_ECDSA_SECP521R1_SHA512, SSL_SIGN_ECDSA_SHA1};
            SSL_set_delegated_credentials(ssl.get(), FIREFOX_DC_SIGALGS, std::size(FIREFOX_DC_SIGALGS));

            // Firefox sends three key shares: one post-quantum, X25519 and P-256. BoringSSL sends
            // only one post-quantum and one classical share by default.
            static constexpr uint16_t FIREFOX_KEY_SHARES[] = {
                    SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1};
            if (!SSL_set1_client_key_shares(ssl.get(), FIREFOX_KEY_SHARES, std::size(FIREFOX_KEY_SHARES))) {
                return "Failed to set client key shares";
            }
        }

        if (!quic) {
            // Pin the ClientHello extension order for every non-Chrome profile so
            // the wire order matches the reference client (Chrome permutes instead).
            // Not applied to QUIC, whose extension set (transport parameters) differs
            // and has no reference order here.
            if (auto [ext_order, ext_order_len] = extension_order_for(profile); ext_order != nullptr) {
                SSL_set_extension_order(ssl.get(), ext_order, ext_order_len);
            }

            // signed_certificate_timestamp: sent by the browser profiles, not by OkHttp/OpenSSL.
            if (browser) {
                SSL_enable_signed_cert_timestamps(ssl.get());
            }
            // OCSP status_request: sent by the browsers and OkHttp, but not by
            // the default `openssl s_client`.
            if (profile != TlsClientProfile::OPENSSL_DEFAULT
                    && SSL_set_tlsext_status_type(ssl.get(), TLSEXT_STATUSTYPE_ocsp) != 1) {
                return "Failed to set OCSP status extension";
            }
            if (profile == TlsClientProfile::OPENSSL_DEFAULT) {
                // Advertise OpenSSL's signature_algorithms verbatim so JA4_c matches,
                // including codepoints BoringSSL cannot itself sign/verify with.
                SSL_set_raw_verify_algorithm_prefs(
                        ssl.get(), OPENSSL_SIGALGS, std::size(OPENSSL_SIGALGS));
            } else {
                auto [sigalgs, sigalgs_len] = sigalgs_for(profile);
                if (!SSL_set_verify_algorithm_prefs(ssl.get(), sigalgs, sigalgs_len)) {
                    return "Failed to set signature algorithms";
                }
            }
        }
    }
#endif // OPENSSL_IS_BORINGSSL

    SSL_set_connect_state(ssl.get());

    if (params.resume_session != nullptr) {
        SSL_set_session(ssl.get(), params.resume_session); // Callee up-refs the session.
    }

    return ssl;
}

} // namespace ag::tls
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
