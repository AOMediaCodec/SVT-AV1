/*
 * Copyright(c) 2026 Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3 Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3 Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at https://www.aomedia.org/license/software-license. If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * https://www.aomedia.org/license/patent-license.
 */

/******************************************************************************
 * @file SvtAv1EncMultiTileApiTest.cc
 *
 * @brief Low-delay encodes with several tiles must not depend on thread timing.
 *
 * Low delay codes one tile group per tile, and the tile groups of a picture run
 * concurrently. Mode decision may then use the state of a neighbouring
 * superblock only when it is in the same tile, and the picture-wide state the
 * tile groups accumulate into (segmentation map, total rate) is reset before
 * any of them starts. These tests check that the bitstream is the same at every
 * lp and from run to run. A race does not always change the bits, so CI also
 * runs these tests under ThreadSanitizer.
 ******************************************************************************/

#include <cstdint>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "EbSvtAv1Enc.h"
#include "gtest/gtest.h"

namespace {

using Params = std::vector<std::pair<std::string, std::string>>;

struct EncodeConfig {
    uint32_t width = 768;
    uint32_t height = 384;
    int frames = 10;
    int lp = 1;
    // Options applied after the defaults of encode()
    Params params;
};

struct EncodeResult {
    bool ok = false;
    std::string error;
    uint64_t hash =
        1469598103934665603ull;  // FNV-1a 64 over every packet, in order
    uint64_t bytes = 0;
    std::vector<uint32_t> packet_sizes;
};

uint32_t xorshift(uint32_t* state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

// A textured picture with a rectangle moving right and down, and per-frame
// noise, so that motion search, mode decision and rate control have work to do.
void fill_frame(const EncodeConfig& cfg, int index, std::vector<uint8_t>* yuv) {
    const uint32_t w = cfg.width;
    const uint32_t h = cfg.height;
    yuv->resize(static_cast<size_t>(w) * h * 3 / 2);
    uint8_t* y = yuv->data();
    uint8_t* u = y + static_cast<size_t>(w) * h;
    uint8_t* v = u + static_cast<size_t>(w / 2) * (h / 2);
    uint32_t state = static_cast<uint32_t>(index) * 40503u + 2654435762u;
    const uint32_t rx = (static_cast<uint32_t>(index) * 7u) % (w / 2);
    const uint32_t ry = (static_cast<uint32_t>(index) * 5u) % (h / 2);
    for (uint32_t r = 0; r < h; r++) {
        for (uint32_t c = 0; c < w; c++) {
            const bool inside =
                c >= rx && c < rx + w / 4 && r >= ry && r < ry + h / 4;
            const uint32_t checker = ((c / 16u + r / 16u) & 1u) ? 0x40u : 0u;
            uint32_t value =
                ((c * 3u + r * 2u + static_cast<uint32_t>(index) * 4u) &
                 0xFFu) ^
                checker;
            value = inside ? 255u - value : value;
            value = (value + (xorshift(&state) & 7u)) & 0xFFu;
            y[static_cast<size_t>(r) * w + c] = static_cast<uint8_t>(value);
        }
    }
    for (uint32_t r = 0; r < h / 2; r++) {
        for (uint32_t c = 0; c < w / 2; c++) {
            const size_t i = static_cast<size_t>(r) * (w / 2) + c;
            u[i] = static_cast<uint8_t>(
                96u + ((c + static_cast<uint32_t>(index)) & 63u));
            v[i] = static_cast<uint8_t>(
                160u - ((r + static_cast<uint32_t>(index)) & 63u));
        }
    }
}

void add_packet(const EbBufferHeaderType* packet, EncodeResult* result) {
    for (uint32_t i = 0; i < packet->n_filled_len; i++) {
        result->hash ^= packet->p_buffer[i];
        result->hash *= 1099511628211ull;
    }
    result->bytes += packet->n_filled_len;
    result->packet_sizes.push_back(packet->n_filled_len);
}

// Encodes cfg.frames pictures as a real-time low-delay session.
EncodeResult encode(const EncodeConfig& cfg) {
    EncodeResult result;
    EbComponentType* handle = nullptr;
    EbSvtAv1EncConfiguration config{};
    if (svt_av1_enc_init_handle(&handle, &config) != EB_ErrorNone) {
        result.error = "svt_av1_enc_init_handle failed";
        return result;
    }
    Params params = {
        {"preset", "11"},
        {"lp", std::to_string(cfg.lp)},
        {"rtc", "1"},
        {"pred-struct", "1"},
        {"hierarchical-levels", "0"},
        {"keyint", "-1"},
        {"recode-loop", "0"},
    };
    params.insert(params.end(), cfg.params.begin(), cfg.params.end());
    for (const auto& option : params) {
        if (svt_av1_enc_parse_parameter(
                &config, option.first.c_str(), option.second.c_str()) !=
            EB_ErrorNone) {
            result.error = "rejected " + option.first + "=" + option.second;
            svt_av1_enc_deinit_handle(handle);
            return result;
        }
    }
    config.source_width = cfg.width;
    config.source_height = cfg.height;
    config.frame_rate_numerator = 30;
    config.frame_rate_denominator = 1;
    config.encoder_bit_depth = 8;
    config.encoder_color_format = EB_YUV420;
    if (svt_av1_enc_set_parameter(handle, &config) != EB_ErrorNone ||
        svt_av1_enc_init(handle) != EB_ErrorNone) {
        result.error = "encoder init failed";
        svt_av1_enc_deinit_handle(handle);
        return result;
    }
    std::vector<uint8_t> yuv;
    bool failed = false;
    for (int i = 0; i < cfg.frames && !failed; i++) {
        fill_frame(cfg, i, &yuv);
        EbSvtIOFormat planes{};
        planes.luma = yuv.data();
        planes.cb = yuv.data() + static_cast<size_t>(cfg.width) * cfg.height;
        planes.cr =
            planes.cb + static_cast<size_t>(cfg.width / 2) * (cfg.height / 2);
        planes.y_stride = cfg.width;
        planes.cb_stride = cfg.width / 2;
        planes.cr_stride = cfg.width / 2;
        EbBufferHeaderType picture{};
        picture.size = sizeof(picture);
        picture.p_buffer = reinterpret_cast<uint8_t*>(&planes);
        picture.n_filled_len = static_cast<uint32_t>(yuv.size());
        picture.pts = i;
        picture.pic_type = EB_AV1_INVALID_PICTURE;
        if (svt_av1_enc_send_picture(handle, &picture) != EB_ErrorNone) {
            result.error = "send_picture failed";
            failed = true;
            break;
        }
        // Low delay: each picture yields its packet before the next one is
        // sent.
        EbBufferHeaderType* packet = nullptr;
        if (svt_av1_enc_get_packet(handle, &packet, 0) != EB_ErrorNone ||
            packet == nullptr) {
            result.error = "get_packet failed";
            failed = true;
            break;
        }
        add_packet(packet, &result);
        svt_av1_enc_release_out_buffer(&packet);
    }
    EbBufferHeaderType eos{};
    eos.size = sizeof(eos);
    eos.flags = EB_BUFFERFLAG_EOS;
    eos.pic_type = EB_AV1_INVALID_PICTURE;
    if (!failed && svt_av1_enc_send_picture(handle, &eos) == EB_ErrorNone) {
        EbBufferHeaderType* packet = nullptr;
        while (svt_av1_enc_get_packet(handle, &packet, 1) == EB_ErrorNone &&
               packet != nullptr) {
            const bool done = (packet->flags & EB_BUFFERFLAG_EOS) != 0;
            if (packet->n_filled_len > 0) {
                add_packet(packet, &result);
            }
            svt_av1_enc_release_out_buffer(&packet);
            if (done) {
                break;
            }
        }
    }
    svt_av1_enc_deinit(handle);
    svt_av1_enc_deinit_handle(handle);
    result.ok = !failed;
    return result;
}

std::string describe(const EncodeConfig& cfg) {
    std::string s = std::to_string(cfg.width) + "x" +
                    std::to_string(cfg.height) + " lp " +
                    std::to_string(cfg.lp);
    for (const auto& option : cfg.params) {
        s += " --" + option.first + " " + option.second;
    }
    return s;
}

// 4x2 tiles of 3x3 superblocks, so that most superblocks have their left or
// top neighbour in another tile.
EncodeConfig tiles() {
    EncodeConfig cfg;
    cfg.params = {{"tile-columns", "2"}, {"tile-rows", "1"}};
    return cfg;
}

EncodeConfig multi_tile() {
    EncodeConfig cfg = tiles();
    cfg.params.insert(cfg.params.end(), {{"rc", "2"}, {"tbr", "3000"}});
    return cfg;
}

// 640 pixels are 10 superblocks, so the last of the 4 tile columns is one
// superblock wide; its tile group must still hand each segment row to the next.
EncodeConfig uneven_tiles() {
    EncodeConfig cfg = multi_tile();
    cfg.width = 640;
    return cfg;
}

// The rtc presets apply the neighbour rule in lpd1_detector_skip_pd0(), most
// often at the faster presets; without rtc, it is applied in pd0_detector().
// Without rtc, low delay has a flat structure only with CRF.
EncodeConfig multi_tile_no_rtc() {
    EncodeConfig cfg = tiles();
    cfg.params.insert(
        cfg.params.end(),
        {{"rtc", "0"}, {"preset", "10"}, {"rc", "0"}, {"crf", "35"}});
    return cfg;
}

// CRF with aq-mode 1 enables segmentation, whose map all tile groups write.
EncodeConfig multi_tile_segmentation() {
    EncodeConfig cfg = tiles();
    cfg.params.insert(cfg.params.end(),
                      {{"rc", "0"}, {"crf", "35"}, {"aq-mode", "1"}});
    return cfg;
}

// A low target makes rtc CBR recode the pictures that would overflow the
// buffer, and the decision reads the total rate the tile groups accumulate.
EncodeConfig multi_tile_recode() {
    EncodeConfig cfg = multi_tile();
    cfg.params.insert(cfg.params.end(), {{"tbr", "300"}, {"recode-loop", "4"}});
    return cfg;
}

struct NamedConfig {
    const char* name;
    EncodeConfig (*make)();
};

void PrintTo(const NamedConfig& cfg, std::ostream* os) {
    *os << cfg.name;
}

std::string config_name(const ::testing::TestParamInfo<NamedConfig>& info) {
    return info.param.name;
}

class MultiTileLowDelay : public ::testing::TestWithParam<NamedConfig> {};

TEST_P(MultiTileLowDelay, SameBitsAtEveryLp) {
    // lp 1 codes the tiles one after another, and lp 6 concurrently.
    EncodeConfig cfg = GetParam().make();
    cfg.lp = 1;
    const EncodeResult lp1 = encode(cfg);
    ASSERT_TRUE(lp1.ok) << lp1.error;
    for (int lp : {2, 6}) {
        cfg.lp = lp;
        const EncodeResult r = encode(cfg);
        ASSERT_TRUE(r.ok) << r.error;
        EXPECT_EQ(lp1.hash, r.hash) << describe(cfg);
        EXPECT_EQ(lp1.packet_sizes, r.packet_sizes) << describe(cfg);
    }
}

TEST_P(MultiTileLowDelay, RepeatableAtLp6) {
    EncodeConfig cfg = GetParam().make();
    cfg.lp = 6;
    const EncodeResult first = encode(cfg);
    ASSERT_TRUE(first.ok) << first.error;
    for (int run = 1; run < 3; run++) {
        const EncodeResult again = encode(cfg);
        ASSERT_TRUE(again.ok) << again.error;
        EXPECT_EQ(first.hash, again.hash) << describe(cfg) << ", run " << run;
        EXPECT_EQ(first.packet_sizes, again.packet_sizes)
            << describe(cfg) << ", run " << run;
    }
}

INSTANTIATE_TEST_SUITE_P(
    Configs, MultiTileLowDelay,
    ::testing::Values(NamedConfig{"Rtc", multi_tile},
                      NamedConfig{"NoRtc", multi_tile_no_rtc},
                      NamedConfig{"Segmentation", multi_tile_segmentation},
                      NamedConfig{"Recode", multi_tile_recode},
                      NamedConfig{"UnevenTiles", uneven_tiles}),
    config_name);

TEST(MultiTileLowDelayRecode, RecodeHappens) {
    // Guards MultiTileLowDelay/*.Recode: without a recode it would not test the
    // reset of the total rate before the recode pass.
    EncodeConfig cfg = multi_tile_recode();
    cfg.params.emplace_back("recode-loop", "0");
    const EncodeResult without = encode(cfg);
    const EncodeResult with = encode(multi_tile_recode());
    ASSERT_TRUE(without.ok && with.ok) << without.error << with.error;
    EXPECT_NE(without.packet_sizes, with.packet_sizes)
        << "no picture was recoded";
}

}  // namespace
