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
#include <openssl/x509.h>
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

static constexpr uint8_t HTTP_ALPN[] = {2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1'};

static std::vector<uint8_t> read_client_hello(SSL *ssl) {
    // Drive the handshake against an in-memory BIO and read out the ClientHello bytes.
    SSL_set0_wbio(ssl, BIO_new(BIO_s_mem()));
    SSL_connect(ssl);
    std::vector<uint8_t> hello(UINT16_MAX);
    int n = BIO_read(SSL_get_wbio(ssl), hello.data(), (int) hello.size());
    EXPECT_GT(n, 0);
    hello.resize(n > 0 ? (size_t) n : 0);
    return hello;
}

// Build the ClientHello bytes (the first TLS record) for the given profile.
static std::vector<uint8_t> build_client_hello(ag::tls::TlsClientProfile profile, const char *sni = "example.org") {
    ag::tls::SslInitParameters params;
    params.profile = profile;
    params.protocol = ag::tls::SslProtocol::TLS;
    // The default `openssl s_client` sends no ALPN; the browser/OkHttp profiles do.
    if (profile != ag::tls::TlsClientProfile::OPENSSL_DEFAULT) {
        params.alpn_protos = {HTTP_ALPN, std::size(HTTP_ALPN)};
    }
    params.sni = sni;
    params.post_quantum = true;

    auto r = ag::tls::make_ssl(params);
    if (!std::holds_alternative<ag::tls::SslPtr>(r)) {
        ADD_FAILURE() << "make_ssl failed: " << std::get<std::string>(r);
        return {};
    }
    ag::tls::SslPtr ssl = std::move(std::get<ag::tls::SslPtr>(r));

    return read_client_hello(ssl.get());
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
            {ag::tls::TlsClientProfile::OKHTTP, "OkHttpAndroid16", "t13d1513h2_8daaf6152771_eca864cca44a"},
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

TEST(MakeSsl, ClientHelloOptions) {
    ag::tls::SslInitParameters params;
    params.profile = ag::tls::TlsClientProfile::BORINGSSL_DEFAULT;
    auto result = ag::tls::make_ssl(params);
    ASSERT_TRUE(std::holds_alternative<ag::tls::SslPtr>(result));
    SSL *ssl = std::get<ag::tls::SslPtr>(result).get();

    // Exercise a different permutation and size from either browser profile.
    constexpr uint16_t ORDER[] = {0x1303, 0x1302, 0x1301};
    constexpr uint16_t DUPLICATE[] = {0x1301, 0x1301, 0x1302};
    constexpr uint16_t LEGACY[] = {0x1301, 0x1302, 0xc02f};
    ASSERT_TRUE(SSL_set_tls13_cipher_order(ssl, ORDER, std::size(ORDER)));
    EXPECT_FALSE(SSL_set_tls13_cipher_order(ssl, ORDER, 2));
    EXPECT_FALSE(SSL_set_tls13_cipher_order(ssl, DUPLICATE, std::size(DUPLICATE)));
    EXPECT_FALSE(SSL_set_tls13_cipher_order(ssl, LEGACY, std::size(LEGACY)));
    SSL_set_enable_ech_grease(ssl, 1);
    ASSERT_TRUE(SSL_set_ech_grease_options(ssl, 256, 0));
    EXPECT_FALSE(SSL_set_ech_grease_options(ssl, UINT16_MAX, 0));

    auto record = read_client_hello(ssl);
    auto hello = ag::tls::test::parse_client_hello({record.data(), record.size()}, false);
    ASSERT_TRUE(hello);
    ASSERT_GE(hello->cipher_suites.size(), std::size(ORDER));
    EXPECT_TRUE(std::equal(std::begin(ORDER), std::end(ORDER), hello->cipher_suites.begin()));
    auto ech = std::ranges::find(
            hello->extension_details, TLSEXT_TYPE_encrypted_client_hello, &ag::tls::test::Extension::type);
    ASSERT_NE(ech, hello->extension_details.end());
    EXPECT_EQ(ech->data.size(), 42 + 256 + 16); // Header, synthetic inner hello and AEAD tag.
}

// Fresh TCP records for localhost with h2 and http/1.1, captured on macOS in December 2026.
TEST(MakeSsl, FirefoxAndSafariWireFormat) {
    using Profile = ag::tls::TlsClientProfile;
    struct Case {
        Profile profile;
        size_t record_size;
        std::vector<uint16_t> tls13;
        std::vector<uint16_t> key_lengths;
        size_t ech_size;
    };
    const Case cases[] = {
            {Profile::FIREFOX, 1887, {0x1301, 0x1303, 0x1302}, {1216, 32, 65}, 282},
            {Profile::SAFARI, 1532, {0x1302, 0x1303, 0x1301}, {1, 1216, 32}, 0},
    };
    for (const auto &c : cases) {
        SCOPED_TRACE((int) c.profile);
        auto record = build_client_hello(c.profile, "localhost");
        EXPECT_EQ(record.size(), c.record_size);
        auto hello = ag::tls::test::parse_client_hello({record.data(), record.size()}, false);
        ASSERT_TRUE(hello);
        EXPECT_EQ(hello->session_id_length, 32);
        EXPECT_EQ(hello->compression_methods, std::vector<uint8_t>{0});
        EXPECT_EQ(hello->key_share_lengths, c.key_lengths);
        const bool grease = c.profile == Profile::SAFARI;
        for (const auto *list : {&hello->cipher_suites, &hello->supported_groups, &hello->supported_versions,
                     &hello->key_share_groups}) {
            ASSERT_FALSE(list->empty());
            EXPECT_EQ(ag::tls::test::is_grease_value(list->front()), grease);
            EXPECT_EQ(std::ranges::count_if(*list, ag::tls::test::is_grease_value), grease ? 1 : 0);
        }
        EXPECT_EQ(std::ranges::count_if(hello->extensions, ag::tls::test::is_grease_value), grease ? 2 : 0);
        auto suites = ag::tls::test::without_grease(hello->cipher_suites);
        ASSERT_GE(suites.size(), c.tls13.size());
        EXPECT_TRUE(std::equal(c.tls13.begin(), c.tls13.end(), suites.begin()));
        auto ech = std::ranges::find(
                hello->extension_details, TLSEXT_TYPE_encrypted_client_hello, &ag::tls::test::Extension::type);
        if (c.ech_size == 0) {
            EXPECT_EQ(ech, hello->extension_details.end());
        } else {
            ASSERT_NE(ech, hello->extension_details.end());
            ASSERT_EQ(ech->data.size(), c.ech_size);
            EXPECT_TRUE(ech->data[4] == 1 || ech->data[4] == 3);
        }
    }
}

// OkHttp 5.3.0 on Android 16, from https://github.com/refraction-networking/utls/pull/392.
TEST(MakeSsl, OkHttpAndroid16CipherSuites) {
    auto record = build_client_hello(ag::tls::TlsClientProfile::OKHTTP);
    auto hello = ag::tls::test::parse_client_hello({record.data(), record.size()}, false);
    ASSERT_TRUE(hello);
    const std::vector<uint16_t> expected = {0x1301, 0x1302, 0x1303, 0xc02b, 0xc02f, 0xc02c, 0xc030, 0xcca9, 0xcca8,
            0xc013, 0xc014, 0x009c, 0x009d, 0x002f, 0x0035};
    EXPECT_EQ(hello->cipher_suites, expected);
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

struct CertificateCompression {
    uint16_t algorithm = 0;
    ssl_cert_compression_func_t compress = nullptr;
};

static int select_alpn(SSL *, const uint8_t **out, uint8_t *out_len, const uint8_t *in, unsigned int in_len, void *) {
    uint8_t *selected = nullptr;
    if (SSL_select_next_proto(&selected, out_len, HTTP_ALPN, sizeof(HTTP_ALPN), in, in_len) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = selected;
    return SSL_TLSEXT_ERR_OK;
}

static void check_transfer(SSL *sender, SSL *receiver, std::string_view message) {
    ASSERT_EQ(SSL_write(sender, message.data(), (int) message.size()), (int) message.size());
    std::string received(message.size(), '\0');
    ASSERT_EQ(SSL_read(receiver, received.data(), (int) received.size()), (int) message.size());
    EXPECT_EQ(received, message);
}

enum class HandshakeMode { TLS12, TLS13, TLS13_RETRY };

/** Let the server select the TLS version without changing the client's advertised versions. */
static void check_handshake(ag::tls::TlsClientProfile profile, HandshakeMode mode,
        CertificateCompression compression = {}, CertificateInput input = CertificateInput::VALID) {
    uint16_t version = mode == HandshakeMode::TLS12 ? TLS1_2_VERSION : TLS1_3_VERSION;
    SCOPED_TRACE((int) profile);
    SCOPED_TRACE((int) mode);
    SCOPED_TRACE(compression.algorithm);
    SCOPED_TRACE((int) input);
    bssl::UniquePtr<SSL_CTX> ctx(SSL_CTX_new(TLS_server_method()));
    ASSERT_TRUE(ctx);
    ASSERT_TRUE(SSL_CTX_set_min_proto_version(ctx.get(), version));
    ASSERT_TRUE(SSL_CTX_set_max_proto_version(ctx.get(), version));
    if (mode == HandshakeMode::TLS13_RETRY) {
        // All seven profiles support P-384 but omit it from the initial key shares.
        constexpr uint16_t GROUP = SSL_GROUP_SECP384R1;
        ASSERT_TRUE(SSL_CTX_set1_group_ids(ctx.get(), &GROUP, 1));
    }
    SSL_CTX_set_alpn_select_cb(ctx.get(), select_alpn, nullptr);
    ASSERT_TRUE(SSL_CTX_use_certificate_file(
            ctx.get(), CLIENTHELLO_TEST_DATA_DIR "/clienthello_test_cert.pem", SSL_FILETYPE_PEM));
    ASSERT_TRUE(SSL_CTX_use_PrivateKey_file(
            ctx.get(), CLIENTHELLO_TEST_DATA_DIR "/clienthello_test_key.pem", SSL_FILETYPE_PEM));
    if (compression.compress) {
        ASSERT_TRUE(SSL_CTX_add_cert_compression_alg(ctx.get(), compression.algorithm, compression.compress, nullptr));
    }
    CompressionState state{input};
    bssl::UniquePtr<SSL> server(SSL_new(ctx.get()));
    ASSERT_TRUE(server);
    SSL_set_app_data(server.get(), &state);
    auto result =
            ag::tls::make_ssl({.profile = profile, .alpn_protos = {HTTP_ALPN, sizeof(HTTP_ALPN)}, .sni = "localhost"});
    ASSERT_TRUE(std::holds_alternative<ag::tls::SslPtr>(result)) << std::get<std::string>(result);
    SSL *client = std::get<ag::tls::SslPtr>(result).get();
    // Trust only the local test certificate, including the hostname check.
    ASSERT_TRUE(
            X509_STORE_add_cert(SSL_CTX_get_cert_store(SSL_get_SSL_CTX(client)), SSL_CTX_get0_certificate(ctx.get())));
    SSL_set_verify(client, SSL_VERIFY_PEER, nullptr);
    ASSERT_TRUE(SSL_set1_host(client, "localhost"));

    BIO *client_io = nullptr;
    BIO *server_io = nullptr;
    ASSERT_TRUE(BIO_new_bio_pair(&client_io, 0, &server_io, 0));
    SSL_set_bio(client, client_io, client_io);
    SSL_set_bio(server.get(), server_io, server_io);
    ASSERT_EQ(SSL_get_error(client, SSL_connect(client)), SSL_ERROR_WANT_READ);
    ASSERT_EQ(SSL_get_error(server.get(), SSL_accept(server.get())), SSL_ERROR_WANT_READ);
    if (mode == HandshakeMode::TLS13_RETRY) {
        ASSERT_EQ(SSL_get_error(client, SSL_connect(client)), SSL_ERROR_WANT_READ);
        ASSERT_EQ(SSL_get_error(server.get(), SSL_accept(server.get())), SSL_ERROR_WANT_READ);
    }
    ASSERT_EQ(state.called, compression.compress != nullptr);
    int result_code = SSL_connect(client);
    // Preserve the existing one-shot Brotli decoder's tolerance of bytes after a complete stream.
    const bool trailing_brotli =
            compression.algorithm == TLSEXT_cert_compression_brotli && input == CertificateInput::TRAILING_BYTE;
    if (input != CertificateInput::VALID && !trailing_brotli) {
        ASSERT_EQ(SSL_get_error(client, result_code), SSL_ERROR_SSL);
        EXPECT_EQ(ERR_GET_REASON(ERR_peek_error()), SSL_R_CERT_DECOMPRESSION_FAILED);
        ERR_clear_error();
        return;
    }
    if (version == TLS1_2_VERSION) {
        // TLS 1.2 needs the server's Finished before the client can complete.
        ASSERT_EQ(SSL_get_error(client, result_code), SSL_ERROR_WANT_READ);
        ASSERT_EQ(SSL_accept(server.get()), 1);
        ASSERT_EQ(SSL_connect(client), 1);
    } else {
        ASSERT_EQ(result_code, 1);
        ASSERT_EQ(SSL_accept(server.get()), 1);
    }
    EXPECT_EQ(SSL_get_verify_result(client), X509_V_OK);
    EXPECT_EQ(SSL_used_hello_retry_request(client), mode == HandshakeMode::TLS13_RETRY);
    EXPECT_STREQ(SSL_get_servername(server.get(), TLSEXT_NAMETYPE_host_name), "localhost");
    for (SSL *peer : {client, server.get()}) {
        EXPECT_EQ(SSL_version(peer), version);
        const uint8_t *alpn = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(peer, &alpn, &len);
        ASSERT_EQ(len, 2u);
        EXPECT_EQ(std::string_view((const char *) alpn, len), "h2");
    }
    check_transfer(client, server.get(), "ping");
    check_transfer(server.get(), client, "pong");
}

TEST(MakeSsl, ProfileHandshakes) {
    using Profile = ag::tls::TlsClientProfile;
    for (auto profile : {Profile::CHROME, Profile::CHROME_CANARY, Profile::FIREFOX, Profile::SAFARI, Profile::OKHTTP,
                 Profile::OPENSSL_DEFAULT, Profile::BORINGSSL_DEFAULT}) {
        check_handshake(profile, HandshakeMode::TLS12);
        check_handshake(profile, HandshakeMode::TLS13);
        check_handshake(profile, HandshakeMode::TLS13_RETRY);
    }
}

TEST(MakeSsl, CompressedCertificateHandshake) {
    using Profile = ag::tls::TlsClientProfile;
    constexpr CertificateCompression ZLIB = {TLSEXT_cert_compression_zlib, compress_cert<TLSEXT_cert_compression_zlib>};
    constexpr CertificateCompression BROTLI = {
            TLSEXT_cert_compression_brotli, compress_cert<TLSEXT_cert_compression_brotli>};
    constexpr CertificateCompression ZSTD = {3, compress_cert<3>};
    for (auto input : {CertificateInput::VALID, CertificateInput::TRUNCATED, CertificateInput::WRONG_LENGTH,
                 CertificateInput::TRAILING_BYTE}) {
        check_handshake(Profile::SAFARI, HandshakeMode::TLS13, ZLIB, input);
        check_handshake(Profile::CHROME, HandshakeMode::TLS13, BROTLI, input);
        check_handshake(Profile::FIREFOX, HandshakeMode::TLS13, ZSTD, input);
    }
    check_handshake(Profile::CHROME_CANARY, HandshakeMode::TLS13, BROTLI);
    check_handshake(Profile::FIREFOX, HandshakeMode::TLS13, ZLIB);
    check_handshake(Profile::FIREFOX, HandshakeMode::TLS13, BROTLI);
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

    // OkHttp 5.3.0 on Android 16.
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
