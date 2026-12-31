/*
 * Copyright(c) 2026 Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 2 Clause License and
 * the Alliance for Open Media Patent License 1.0. If the BSD 2 Clause License
 * was not distributed with this source code in the LICENSE file, you can
 * obtain it at https://www.aomedia.org/license/software-license. If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * https://www.aomedia.org/license/patent-license.
 */

/******************************************************************************
 * @file SvtAv1EncSuperresApiTest.cc
 *
 * @brief Encodes with super-res at sizes that are not a multiple of 8 and
 *        checks that the coded frame size is the source size.
 *
 * The encoder pads its input to a multiple of 8. Super-res used to code the
 * padded size, which is larger than the maximum in the sequence header and
 * can hold more loop restoration units than were allocated.
 ******************************************************************************/

#include <cstdint>
#include <vector>

#include "EbSvtAv1.h"
#include "EbSvtAv1Enc.h"
#include "gtest/gtest.h"

namespace {

constexpr int kFrames = 3;

struct SuperresParam {
    uint32_t width;
    uint32_t height;
};

std::vector<uint8_t> encode(const SuperresParam& prm) {
    std::vector<uint8_t> bitstream;
    EbComponentType* enc = nullptr;
    EbSvtAv1EncConfiguration cfg{};
    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_init_handle(&enc, &cfg));
    cfg.source_width = prm.width;
    cfg.source_height = prm.height;
    cfg.enc_mode = 8;
    cfg.level_of_parallelism = 1;
    cfg.screen_content_mode = 0;
    cfg.enable_restoration_filtering = 1;
    cfg.superres_mode = SUPERRES_FIXED;
    cfg.superres_denom = 16;
    cfg.superres_kf_denom = 16;
    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_set_parameter(enc, &cfg));
    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_init(enc));

    const uint32_t chroma_width = (prm.width + 1) / 2;
    const uint32_t chroma_height = (prm.height + 1) / 2;
    std::vector<uint8_t> luma(prm.width * prm.height);
    std::vector<uint8_t> chroma(chroma_width * chroma_height, 128);
    EbSvtIOFormat frame{};
    frame.luma = luma.data();
    frame.cb = chroma.data();
    frame.cr = chroma.data();
    frame.y_stride = prm.width;
    frame.cb_stride = chroma_width;
    frame.cr_stride = chroma_width;

    uint32_t seed = 1;
    for (int fi = 0; fi < kFrames; ++fi) {
        for (size_t i = 0; i < luma.size(); ++i) {
            seed = seed * 1664525u + 1013904223u;
            luma[i] = (uint8_t)(i * 7 + fi * 13 + (seed >> 28));
        }
        EbBufferHeaderType in{};
        in.size = sizeof(in);
        in.p_buffer = reinterpret_cast<uint8_t*>(&frame);
        in.n_filled_len = (uint32_t)(luma.size() + 2 * chroma.size());
        in.pts = fi;
        in.pic_type = EB_AV1_INVALID_PICTURE;
        EXPECT_EQ(EB_ErrorNone, svt_av1_enc_send_picture(enc, &in));
    }
    EbBufferHeaderType eos_hdr{};
    eos_hdr.size = sizeof(eos_hdr);
    eos_hdr.flags = EB_BUFFERFLAG_EOS;
    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_send_picture(enc, &eos_hdr));

    bool eos = false;
    while (!eos) {
        EbBufferHeaderType* pkt = nullptr;
        if (svt_av1_enc_get_packet(enc, &pkt, 1) != EB_ErrorNone) {
            ADD_FAILURE() << "no packet before the end of the stream";
            break;
        }
        eos = (pkt->flags & EB_BUFFERFLAG_EOS) != 0;
        bitstream.insert(
            bitstream.end(), pkt->p_buffer, pkt->p_buffer + pkt->n_filled_len);
        svt_av1_enc_release_out_buffer(&pkt);
    }

    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_deinit(enc));
    EXPECT_EQ(EB_ErrorNone, svt_av1_enc_deinit_handle(enc));
    return bitstream;
}

class BitReader {
  public:
    explicit BitReader(const uint8_t* data) : data_(data) {
    }
    uint32_t f(int n) {
        uint32_t v = 0;
        for (; n > 0; --n, ++pos_) {
            v = (v << 1) | ((data_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1);
        }
        return v;
    }

  private:
    const uint8_t* data_;
    size_t pos_ = 0;
};

// Checks the sequence header and the header of the first (key) frame.
void check_frame_size(const std::vector<uint8_t>& bs,
                      const SuperresParam& prm) {
    size_t pos = 0;
    while (pos < bs.size()) {
        const uint32_t type = (bs[pos] >> 3) & 0xf;
        ASSERT_EQ(2, bs[pos] & 6) << "no extension and a size field expected";
        ++pos;
        size_t size = 0;
        for (int shift = 0;; shift += 7) {
            size |= (size_t)(bs[pos] & 0x7f) << shift;
            if (!(bs[pos++] & 0x80)) {
                break;
            }
        }
        ASSERT_LE(pos + size, bs.size());
        BitReader r(&bs[pos]);
        if (type == 1) {            // OBU_SEQUENCE_HEADER
            r.f(3);                 // seq_profile
            ASSERT_EQ(0u, r.f(3));  // still, reduced header, timing info
            const bool delay_present = r.f(1);  // initial_display_delay
            ASSERT_EQ(0u, r.f(5));              // operating_points_cnt_minus_1
            r.f(12);                            // operating_point_idc
            if (r.f(5) > 7) {                   // seq_level_idx
                r.f(1);                         // seq_tier
            }
            if (delay_present && r.f(1)) {
                r.f(4);  // initial_display_delay_minus_1
            }
            const int width_bits = (int)r.f(4) + 1;
            const int height_bits = (int)r.f(4) + 1;
            EXPECT_EQ(prm.width, r.f(width_bits) + 1);
            EXPECT_EQ(prm.height, r.f(height_bits) + 1);
        } else if (type == 3 || type == 6) {  // OBU_FRAME_HEADER / OBU_FRAME
            // show_existing_frame = 0, frame_type = KEY_FRAME, show_frame = 1
            ASSERT_EQ(1u, r.f(4));
            r.f(1);                 // disable_cdf_update
            ASSERT_EQ(0u, r.f(1));  // allow_screen_content_tools
            EXPECT_EQ(0u, r.f(1))
                << "the frame size differs from the sequence header";
            return;
        }
        pos += size;
    }
    ADD_FAILURE() << "no frame header";
}

class SvtAv1SuperresApiTest : public ::testing::TestWithParam<SuperresParam> {};

TEST_P(SvtAv1SuperresApiTest, CodesSourceSize) {
    check_frame_size(encode(GetParam()), GetParam());
}

// 384 is where a second 256x256 restoration unit starts: 382 has one unit, the
// padded size two.
INSTANTIATE_TEST_SUITE_P(Superres, SvtAv1SuperresApiTest,
                         ::testing::Values(SuperresParam{382, 64},
                                           SuperresParam{64, 382},
                                           SuperresParam{250, 190}));

}  // namespace
