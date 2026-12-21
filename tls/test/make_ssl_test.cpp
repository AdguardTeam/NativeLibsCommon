#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <openssl/bio.h>
#include <openssl/ssl.h>

#ifdef OPENSSL_IS_BORINGSSL
#include <brotli/encode.h>
#include <openssl/bytestring.h>
#include <openssl/err.h>
#include <zlib.h>
#include <zstd.h>
#endif

#include "common/tls/make_ssl.h"

#include "client_hello.h"
#include "ja4.h"

// A truncated handshake message must be rejected. The record has a 4-byte handshake header
// that declares a 38-byte body, but the record carries only 35 body bytes.
TEST(MakeSsl, RejectsTruncatedClientHello) {
    // TLS record: handshake, TLS 1.2, 39 bytes; ClientHello declares 38 body bytes.
    std::vector<uint8_t> record = {0x16, 0x03, 0x03, 0x00, 0x27, 0x01, 0x00, 0x00, 0x26};
    record.resize(record.size() + 35, 0);
    EXPECT_FALSE(ag::tls::test::parse_client_hello({record.data(), record.size()}, false).has_value());
    EXPECT_TRUE(ag::ja4::compute({record.data(), record.size()}, false).empty());
}

TEST(MakeSsl, RejectsMalformedCertificateCompression) {
    // Keep the enclosing handshake and extension lengths valid so only the list parser can reject the input.
    auto parse = [](std::vector<uint8_t> body) {
        auto len = (uint8_t) body.size();
        std::vector<uint8_t> hello = {1, 0, 0, (uint8_t) (47 + len), 3, 3};
        hello.resize(hello.size() + 32, 0); // Client random
        hello.insert(hello.end(),
                {0, 0, 2, 0x13, 1, 1, 0, // Empty session ID, one cipher, null compression
                        0, (uint8_t) (4 + len), 0, 27, 0, len});
        hello.insert(hello.end(), body.begin(), body.end());
        return ag::tls::test::parse_client_hello({hello.data(), hello.size()}, true);
    };
    ASSERT_TRUE(parse({2, 0, 1}));
    EXPECT_FALSE(parse({}));
    EXPECT_FALSE(parse({0}));
    EXPECT_FALSE(parse({1, 0}));
    EXPECT_FALSE(parse({4, 0, 1}));
    EXPECT_FALSE(parse({2, 0, 1, 0, 2}));
}

// Only BoringSSL builds implement the browser profiles.
#ifdef OPENSSL_IS_BORINGSSL

// Build the ClientHello bytes (the first TLS record) for the given profile.
static std::vector<uint8_t> build_client_hello(ag::tls::TlsClientProfile profile, const char *sni = "example.org") {
    static constexpr uint8_t H2_ALPN[] = {2, 'h', '2'};

    ag::tls::SslInitParameters params;
    params.profile = profile;
    params.protocol = ag::tls::SslProtocol::TLS;
    // The default `openssl s_client` sends no ALPN; the browser/OkHttp profiles do.
    if (profile != ag::tls::TlsClientProfile::OPENSSL_DEFAULT) {
        params.alpn_protos = {H2_ALPN, std::size(H2_ALPN)};
    }
    params.sni = sni;
    params.post_quantum = true;

    auto r = ag::tls::make_ssl(params);
    if (!std::holds_alternative<ag::tls::SslPtr>(r)) {
        ADD_FAILURE() << "make_ssl failed: " << std::get<std::string>(r);
        return {};
    }
    ag::tls::SslPtr ssl = std::move(std::get<ag::tls::SslPtr>(r));

    // Drive the handshake against an in-memory BIO and read out the ClientHello bytes.
    SSL_set0_wbio(ssl.get(), BIO_new(BIO_s_mem()));
    SSL_connect(ssl.get());
    std::vector<uint8_t> hello(UINT16_MAX);
    int n = BIO_read(SSL_get_wbio(ssl.get()), hello.data(), (int) hello.size());
    EXPECT_GT(n, 0);
    hello.resize(n > 0 ? (size_t) n : 0);
    return hello;
}

// Build a ClientHello for the given profile and return its JA4 fingerprint.
static std::string client_hello_ja4(ag::tls::TlsClientProfile profile) {
    std::vector<uint8_t> hello = build_client_hello(profile);
    if (hello.empty()) {
        return {};
    }
    return ag::ja4::compute({hello.data(), hello.size()}, false);
}

// Returns the ClientHello extension types for |profile| in wire order, with
// GREASE (RFC 8701) and padding stripped. Unlike JA4 — which sorts the extension
// list before hashing — this preserves order, so it guards the fixed extension
// ordering that the Safari and Firefox profiles must reproduce.
static std::vector<uint16_t> client_hello_extensions(
        ag::tls::TlsClientProfile profile, const char *sni = "example.org") {
    std::vector<uint8_t> h = build_client_hello(profile, sni);
    std::optional<ag::tls::test::ClientHello> hello = ag::tls::test::parse_client_hello({h.data(), h.size()}, false);
    if (!hello.has_value()) {
        return {};
    }

    std::vector<uint16_t> out;
    for (uint16_t type : hello->extensions) {
        if (!ag::tls::test::is_grease_value(type) && type != TLSEXT_TYPE_padding) {
            out.push_back(type);
        }
    }
    return out;
}

// Sanity-checks the make_ssl against the JA4 fingerprints captured from the reference
// wreq/browser implementations.
TEST(MakeSsl, Ja4Profiles) {
    struct Case {
        ag::tls::TlsClientProfile profile;
        const char *name;
        const char *expected;
    };
    const Case cases[] = {
            // Reference captured from Chrome stable (November 2026). The resumption `pre_shared_key`
            // extension is excluded, because the test ClientHello does not resume a session.
            {ag::tls::TlsClientProfile::CHROME, "Chrome", "t13d1517h2_8daaf6152771_cb7bf5808d99"},
            // Reference captured from Chrome Canary (November 2026): the same as Chrome stable.
            {ag::tls::TlsClientProfile::CHROME_CANARY, "ChromeCanary", "t13d1517h2_8daaf6152771_cb7bf5808d99"},
            {ag::tls::TlsClientProfile::SAFARI, "Safari26", "t13d2013h2_a09f3c656075_7f0f34a4126d"},
            {ag::tls::TlsClientProfile::FIREFOX, "Firefox159", "t13d1517h2_8daaf6152771_3cbfd9057e0d"},
            {ag::tls::TlsClientProfile::OKHTTP, "OkHttp5", "t13d1613h2_46e7e9700bed_eca864cca44a"},
            // Reference captured from `openssl s_client -servername ... ` (OpenSSL 3.6.2).
            {ag::tls::TlsClientProfile::OPENSSL_DEFAULT, "OpenSSL3.6", "t13d301100_1d37bd780c83_8e6e362c5eac"},
            // Library-default ClientHello (no mimicry). Informational: tracks the BoringSSL version,
            // so it is printed but not asserted — a bump is expected to move it. The next move to
            // watch for is ML-DSA: boring-2026-05-08 can verify it but does not advertise it here
            // (see the note in make_ssl.cpp), so when a later BoringSSL adds the codepoints to its
            // default verify list, this fingerprint gains them without any change on our side.
            {ag::tls::TlsClientProfile::BORINGSSL_DEFAULT, "BoringSSLDefault", ""},
    };
    for (const auto &c : cases) {
        std::string ja4 = client_hello_ja4(c.profile);
        fprintf(stderr, "[JA4 %-8s] %s\n", c.name, ja4.c_str());
        EXPECT_FALSE(ja4.empty()) << c.name;
        if (c.expected[0] != '\0') {
            EXPECT_EQ(c.expected, ja4) << c.name << ": JA4 mismatch vs reference";
        }
    }
}

// The profile-side lists that the weekly browser test compares. Pin them here so a change in
// make_ssl.cpp fails `make test`, not only the weekly macOS run.
TEST(MakeSsl, ParsedClientHelloFields) {
    struct Case {
        ag::tls::TlsClientProfile profile;
        const char *name;
        std::vector<uint16_t> groups;
        std::vector<uint16_t> key_share_groups;
        std::vector<uint16_t> supported_versions;
    };
    const std::vector<uint16_t> key_shares = {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519};
    const std::vector<uint16_t> firefox_key_shares = {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1};
    const std::vector<uint16_t> versions = {0x0304, 0x0303};
    const Case cases[] = {
            {ag::tls::TlsClientProfile::CHROME, "CHROME",
                    {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1}, key_shares,
                    versions},
            {ag::tls::TlsClientProfile::CHROME_CANARY, "CHROME_CANARY",
                    {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1}, key_shares,
                    versions},
            {ag::tls::TlsClientProfile::FIREFOX, "FIREFOX",
                    {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1,
                            SSL_GROUP_SECP521R1},
                    firefox_key_shares, versions},
            {ag::tls::TlsClientProfile::SAFARI, "SAFARI",
                    {SSL_GROUP_X25519_MLKEM768, SSL_GROUP_X25519, SSL_GROUP_SECP256R1, SSL_GROUP_SECP384R1,
                            SSL_GROUP_SECP521R1},
                    key_shares, versions},
    };
    for (const auto &c : cases) {
        std::vector<uint8_t> h = build_client_hello(c.profile);
        std::optional<ag::tls::test::ClientHello> hello =
                ag::tls::test::parse_client_hello({h.data(), h.size()}, false);
        ASSERT_TRUE(hello.has_value()) << c.name;
        EXPECT_EQ(c.groups, ag::tls::test::without_grease(hello->supported_groups)) << c.name;
        EXPECT_EQ(c.key_share_groups, ag::tls::test::without_grease(hello->key_share_groups)) << c.name;
        EXPECT_EQ(c.supported_versions, ag::tls::test::without_grease(hello->supported_versions)) << c.name;
    }
}

TEST(MakeSsl, CertificateCompression) {
    using Profile = ag::tls::TlsClientProfile;
    struct Case {
        Profile profile;
        std::vector<uint16_t> algorithms;
    };
    const Case cases[] = {
            {Profile::CHROME, {2}},
            {Profile::CHROME_CANARY, {2}},
            {Profile::SAFARI, {1}},
            {Profile::FIREFOX, {1, 2, 3}},
            {Profile::OKHTTP, {}},
            {Profile::OPENSSL_DEFAULT, {}},
            {Profile::BORINGSSL_DEFAULT, {}},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE((int) c.profile);
        auto record = build_client_hello(c.profile);
        auto hello = ag::tls::test::parse_client_hello({record.data(), record.size()}, false);
        ASSERT_TRUE(hello);
        EXPECT_EQ(std::ranges::count(hello->extensions, TLSEXT_TYPE_cert_compression), c.algorithms.empty() ? 0 : 1);
        EXPECT_EQ(hello->cert_compression, c.algorithms);
    }
}

enum class CertificateInput { VALID, TRUNCATED, WRONG_LENGTH, TRAILING_BYTE };

struct CompressionState {
    CertificateInput input;
    bool called = false;
};

// BoringSSL writes the original length into CompressedCertificate before calling the compressor.
template <uint16_t ALGORITHM>
static int compress_cert(SSL *ssl, CBB *out, const uint8_t *in, size_t in_len) {
    auto *state = static_cast<CompressionState *>(SSL_get_app_data(ssl));
    state->called = true;
    if (state->input == CertificateInput::WRONG_LENGTH) {
        // Produce a valid stream that decodes to one byte less than advertised.
        --in_len;
    }
    std::vector<uint8_t> data;
    size_t size;
    if constexpr (ALGORITHM == TLSEXT_cert_compression_zlib) {
        uLongf len = compressBound((uLong) in_len);
        data.resize(len);
        if (compress(data.data(), &len, in, (uLong) in_len) != Z_OK) {
            return 0;
        }
        size = len;
    } else if constexpr (ALGORITHM == TLSEXT_cert_compression_brotli) {
        size = BrotliEncoderMaxCompressedSize(in_len);
        data.resize(size);
        if (!BrotliEncoderCompress(BROTLI_DEFAULT_QUALITY, BROTLI_DEFAULT_WINDOW, BROTLI_MODE_GENERIC, in_len, in,
                    &size, data.data())) {
            return 0;
        }
    } else {
        data.resize(ZSTD_compressBound(in_len));
        size = ZSTD_compress(data.data(), data.size(), in, in_len, ZSTD_CLEVEL_DEFAULT);
        if (ZSTD_isError(size)) {
            return 0;
        }
    }
    if (state->input == CertificateInput::TRUNCATED) {
        --size;
    }
    return CBB_add_bytes(out, data.data(), size)
            && (state->input != CertificateInput::TRAILING_BYTE || CBB_add_u8(out, 0));
}

TEST(MakeSsl, CompressedCertificateHandshake) {
    using Profile = ag::tls::TlsClientProfile;
    constexpr uint16_t ZSTD_ID = 3;
    struct Case {
        Profile profile;
        uint16_t algorithm;
        ssl_cert_compression_func_t compress;
    };
    const Case cases[] = {
            {Profile::SAFARI, TLSEXT_cert_compression_zlib, compress_cert<TLSEXT_cert_compression_zlib>},
            {Profile::CHROME, TLSEXT_cert_compression_brotli, compress_cert<TLSEXT_cert_compression_brotli>},
            {Profile::FIREFOX, ZSTD_ID, compress_cert<ZSTD_ID>},
    };
    auto handshake = [](const Case &c, CertificateInput input) {
        SCOPED_TRACE(c.algorithm);
        SCOPED_TRACE((int) input);
        bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_server_method()));
        ASSERT_TRUE(ctx);
        ASSERT_TRUE(SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION));
        ASSERT_TRUE(SSL_CTX_use_certificate_file(
                ctx.get(), CLIENTHELLO_TEST_DATA_DIR "/clienthello_test_cert.pem", SSL_FILETYPE_PEM));
        ASSERT_TRUE(SSL_CTX_use_PrivateKey_file(
                ctx.get(), CLIENTHELLO_TEST_DATA_DIR "/clienthello_test_key.pem", SSL_FILETYPE_PEM));
        ASSERT_TRUE(SSL_CTX_add_cert_compression_alg(ctx.get(), c.algorithm, c.compress, nullptr));
        CompressionState state{input};
        bssl::UniquePtr<SSL> server(SSL_new(ctx.get()));
        ASSERT_TRUE(server);
        SSL_set_app_data(server.get(), &state);
        auto result = ag::tls::make_ssl({.profile = c.profile});
        ASSERT_TRUE(std::holds_alternative<ag::tls::SslPtr>(result));
        SSL *client = std::get<ag::tls::SslPtr>(result).get();
        BIO *client_io = nullptr;
        BIO *server_io = nullptr;
        ASSERT_TRUE(BIO_new_bio_pair(&client_io, 0, &server_io, 0));
        SSL_set_bio(client, client_io, client_io);
        SSL_set_bio(server.get(), server_io, server_io);

        ASSERT_EQ(SSL_get_error(client, SSL_connect(client)), SSL_ERROR_WANT_READ);
        ASSERT_EQ(SSL_get_error(server.get(), SSL_accept(server.get())), SSL_ERROR_WANT_READ);
        ASSERT_TRUE(state.called);
        int result_code = SSL_connect(client);
        if (input == CertificateInput::VALID) {
            ASSERT_EQ(result_code, 1);
            ASSERT_EQ(SSL_accept(server.get()), 1);
        } else {
            ASSERT_EQ(SSL_get_error(client, result_code), SSL_ERROR_SSL);
            EXPECT_EQ(ERR_GET_REASON(ERR_peek_error()), SSL_R_CERT_DECOMPRESSION_FAILED);
            ERR_clear_error();
        }
    };
    for (const auto &c : cases) {
        handshake(c, CertificateInput::VALID);
        handshake(c, CertificateInput::TRUNCATED);
        handshake(c, CertificateInput::WRONG_LENGTH);
        if (c.algorithm == TLSEXT_cert_compression_zlib) {
            handshake(c, CertificateInput::TRAILING_BYTE);
        }
    }
}

// Returns the body of the first ClientHello extension of |type| for |profile|, or nullopt if the
// extension is not sent.
static std::optional<std::vector<uint8_t>> client_hello_extension(ag::tls::TlsClientProfile profile, uint16_t type) {
    std::vector<uint8_t> h = build_client_hello(profile);
    std::optional<ag::tls::test::ClientHello> hello = ag::tls::test::parse_client_hello({h.data(), h.size()}, false);
    if (!hello.has_value()) {
        return std::nullopt;
    }
    for (const ag::tls::test::Extension &extension : hello->extension_details) {
        if (extension.type == type) {
            return extension.data;
        }
    }
    return std::nullopt;
}

// Both Chrome profiles send `trust_anchors` with Chrome's ID list and a GREASE value at the head of
// signature_algorithms. No profile sends `server_padding`: Chrome Canary stopped sending it. The other
// profiles send none of these.
TEST(MakeSsl, ChromeExtensions) {
    // The whole `trust_anchors` extension body (16-bit list length, then 28 length-prefixed IDs),
    // copied verbatim from a captured Chrome ClientHello. It is kept as hex, separately from the
    // table in make_ssl.cpp, so that an error in either copy makes this test fail.
    static constexpr std::string_view TRUST_ANCHORS_HEX =
            "00b80582df1302010582df1302060582df13020d0582df13020e0582df13020f0582df1302120582"
            "df1302130582df13021408839a648c9b2d010708839a648c9b2d010808839a648c9b2d010908839a"
            "648c9b2d010a08839a648c9b2d010b08839a648c9b2d010c08839a648c9b2d010d08839a648c9b2d"
            "011208839a648c9b2d011304d679090104d679090404d679090504d679090604d679090704d67909"
            "0804d679090a04d679090b04d679090c04d679090d04d679090f";
    std::vector<uint8_t> trust_anchors_expected;
    for (size_t i = 0; i + 1 < TRUST_ANCHORS_HEX.size(); i += 2) {
        trust_anchors_expected.push_back(
                (uint8_t) std::stoul(std::string(TRUST_ANCHORS_HEX.substr(i, 2)), nullptr, 16));
    }
    ASSERT_EQ(2 + 184, trust_anchors_expected.size());

    for (auto profile : {ag::tls::TlsClientProfile::CHROME, ag::tls::TlsClientProfile::CHROME_CANARY}) {
        EXPECT_FALSE(client_hello_extension(profile, TLSEXT_TYPE_server_padding).has_value());

        auto anchors = client_hello_extension(profile, TLSEXT_TYPE_trust_anchors);
        ASSERT_TRUE(anchors.has_value());
        EXPECT_EQ(trust_anchors_expected, *anchors);

        auto sigalgs = client_hello_extension(profile, TLSEXT_TYPE_signature_algorithms);
        ASSERT_TRUE(sigalgs.has_value());
        ASSERT_GE(sigalgs->size(), 4);
        EXPECT_TRUE(ag::tls::test::is_grease_value((uint16_t) (((*sigalgs)[2] << 8) | (*sigalgs)[3])));
    }

    for (auto profile :
            {ag::tls::TlsClientProfile::SAFARI, ag::tls::TlsClientProfile::FIREFOX, ag::tls::TlsClientProfile::OKHTTP,
                    ag::tls::TlsClientProfile::OPENSSL_DEFAULT, ag::tls::TlsClientProfile::BORINGSSL_DEFAULT}) {
        EXPECT_FALSE(client_hello_extension(profile, TLSEXT_TYPE_trust_anchors).has_value());
        EXPECT_FALSE(client_hello_extension(profile, TLSEXT_TYPE_server_padding).has_value());
    }
}

// SNI is optional: a null host name must produce a working `SSL`
// object with no server_name extension, rather than an error or a crash.
TEST(MakeSsl, NoSni) {
    auto exts = client_hello_extensions(ag::tls::TlsClientProfile::CHROME, nullptr);
    EXPECT_FALSE(exts.empty());
    EXPECT_EQ(exts.end(), std::find(exts.begin(), exts.end(), TLSEXT_TYPE_server_name));

    // A regular host name still gets one.
    std::vector<uint16_t> exts_chrome = client_hello_extensions(ag::tls::TlsClientProfile::CHROME);
    EXPECT_NE(exts_chrome.end(), std::find(exts_chrome.begin(), exts_chrome.end(), TLSEXT_TYPE_server_name));
}

// The Safari and Firefox profiles must emit ClientHello extensions in a fixed,
// browser-authentic order (Chrome permutes instead, the rest keep BoringSSL's
// default order). JA4 sorts extensions before hashing and would not catch a
// regression here, so assert the raw wire order explicitly. Orders mirror the
// wreq/BoringSSL browser-imitation reference.
TEST(MakeSsl, ExtensionOrder) {
    const std::vector<uint16_t> safari_expected = {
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
    EXPECT_EQ(safari_expected, client_hello_extensions(ag::tls::TlsClientProfile::SAFARI));

    const std::vector<uint16_t> firefox_expected = {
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
    EXPECT_EQ(firefox_expected, client_hello_extensions(ag::tls::TlsClientProfile::FIREFOX));

    // OkHttp / Conscrypt (btls default / pristine-upstream BoringSSL order).
    const std::vector<uint16_t> okhttp_expected = {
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
    EXPECT_EQ(okhttp_expected, client_hello_extensions(ag::tls::TlsClientProfile::OKHTTP));

    // `openssl s_client` order (captured from OpenSSL 3.6).
    const std::vector<uint16_t> openssl_expected = {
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
    EXPECT_EQ(openssl_expected, client_hello_extensions(ag::tls::TlsClientProfile::OPENSSL_DEFAULT));
}

#endif // OPENSSL_IS_BORINGSSL
