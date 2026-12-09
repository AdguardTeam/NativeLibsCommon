#pragma once

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <string_view>
#include <vector>

#include "common/defs.h"

#include <nghttp2/nghttp2.h>

namespace ag::http::test {

struct Header {
    std::string_view name;
    std::string_view value;
};

/**
 * Build a raw HTTP/2 HEADERS frame with the given header list.
 * The header block is HPACK-encoded with a fresh deflater.
 * @param stream_id Stream identifier
 * @param headers Header list to encode
 * @param end_headers Set the END_HEADERS flag
 * @param end_stream Set the END_STREAM flag
 * @return The frame bytes, or an empty vector on error
 */
inline std::vector<uint8_t> make_headers_frame(
        uint32_t stream_id, std::initializer_list<Header> headers, bool end_headers, bool end_stream) {
    nghttp2_hd_deflater *deflater = nullptr;
    if (nghttp2_hd_deflate_new(&deflater, 4096) != 0) {
        return {};
    }

    std::vector<nghttp2_nv> nva;
    nva.reserve(headers.size());
    for (const Header &header : headers) {
        nva.push_back(nghttp2_nv{
                .name = (uint8_t *) header.name.data(),
                .value = (uint8_t *) header.value.data(),
                .namelen = header.name.size(),
                .valuelen = header.value.size(),
                .flags = NGHTTP2_NV_FLAG_NONE,
        });
    }

    std::vector<uint8_t> block(nghttp2_hd_deflate_bound(deflater, nva.data(), nva.size()));
    ssize_t block_len = nghttp2_hd_deflate_hd(deflater, block.data(), block.size(), nva.data(), nva.size());
    nghttp2_hd_deflate_del(deflater);
    if (block_len < 0) {
        return {};
    }
    block.resize(size_t(block_len));

    uint8_t flags = uint8_t((end_headers ? NGHTTP2_FLAG_END_HEADERS : 0) | (end_stream ? NGHTTP2_FLAG_END_STREAM : 0));
    std::vector<uint8_t> frame(9 + block.size());
    frame[0] = uint8_t((block.size() >> 16) & 0xff);
    frame[1] = uint8_t((block.size() >> 8) & 0xff);
    frame[2] = uint8_t(block.size() & 0xff);
    frame[3] = NGHTTP2_HEADERS;
    frame[4] = flags;
    frame[5] = uint8_t((stream_id >> 24) & 0xff);
    frame[6] = uint8_t((stream_id >> 16) & 0xff);
    frame[7] = uint8_t((stream_id >> 8) & 0xff);
    frame[8] = uint8_t(stream_id & 0xff);
    std::memcpy(frame.data() + 9, block.data(), block.size());
    return frame;
}

/**
 * Build a raw HTTP/2 DATA frame.
 * @param stream_id Stream identifier
 * @param data Frame payload
 * @param end_stream Set the END_STREAM flag
 * @return The frame bytes
 */
inline std::vector<uint8_t> make_data_frame(uint32_t stream_id, ag::Uint8View data, bool end_stream) {
    std::vector<uint8_t> frame(9 + data.size());
    frame[0] = uint8_t((data.size() >> 16) & 0xff);
    frame[1] = uint8_t((data.size() >> 8) & 0xff);
    frame[2] = uint8_t(data.size() & 0xff);
    frame[3] = NGHTTP2_DATA;
    frame[4] = end_stream ? NGHTTP2_FLAG_END_STREAM : 0;
    frame[5] = uint8_t((stream_id >> 24) & 0xff);
    frame[6] = uint8_t((stream_id >> 16) & 0xff);
    frame[7] = uint8_t((stream_id >> 8) & 0xff);
    frame[8] = uint8_t(stream_id & 0xff);
    if (!data.empty()) {
        std::memcpy(frame.data() + 9, data.data(), data.size());
    }
    return frame;
}

} // namespace ag::http::test
