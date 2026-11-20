// Copyright (C) 2021 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "goldfish/media/MediaSnapshotHelper.h"

#include <utility>

#include "absl/log/log.h"
#include "absl/strings/str_cat.h"

#include "android/status/status_macros.h"
#include "goldfish/media/H264NaluParser.h"
#include "goldfish/media/HevcNaluParser.h"
#include "goldfish/media/VpxFrameParser.h"

namespace goldfish::media {

namespace {

constexpr uint32_t kTagH264 = 264;
constexpr uint32_t kTagHevc = 265;
constexpr uint32_t kTagVp8 = 8;
constexpr uint32_t kTagVp9 = 9;
constexpr uint32_t kTagAv1 = 1;

void InspectAv1Obus(const uint8_t* data, size_t size, std::vector<uint8_t>* seq_obu,
                    bool* has_seq_obu, bool* has_frame_obu) {
    *has_seq_obu = false;
    *has_frame_obu = false;
    if (seq_obu != nullptr) {
        seq_obu->clear();
    }
    if (data == nullptr || size == 0) {
        return;
    }
    constexpr uint8_t kObuSequenceHeader = 1;
    constexpr uint8_t kObuFrameHeader = 3;
    constexpr uint8_t kObuFrame = 6;
    constexpr uint8_t kObuRedundantFrameHeader = 7;

    size_t offset = 0;
    while (offset < size) {
        const size_t obu_start = offset;
        const uint8_t header = data[offset++];
        if ((header & 0x80U) != 0) {
            return;
        }
        const uint8_t obu_type = (header >> 3U) & 0x0FU;
        const bool extension_flag = (header & 0x04U) != 0;
        const bool has_size_field = (header & 0x02U) != 0;
        if (extension_flag) {
            if (offset >= size) {
                return;
            }
            ++offset;
        }
        uint64_t obu_size = size - offset;
        if (has_size_field) {
            if (!ReadAv1Leb128(data, size, &offset, &obu_size) || obu_size > size - offset) {
                return;
            }
        }
        const size_t obu_end = offset + static_cast<size_t>(obu_size);
        if (obu_type == kObuSequenceHeader && obu_size >= 1) {
            const uint8_t seq_profile = (data[offset] >> 5U) & 0x07U;
            if (seq_profile <= 2U) {
                *has_seq_obu = true;
                if (seq_obu != nullptr) {
                    seq_obu->assign(data + obu_start, data + obu_end);
                }
            }
        } else if ((obu_type == kObuFrameHeader || obu_type == kObuFrame ||
                    obu_type == kObuRedundantFrameHeader) &&
                   obu_size >= 1) {
            *has_frame_obu = true;
        }
        if (!has_size_field) {
            break;
        }
        offset = obu_end;
    }
}

}  // namespace

bool MediaSnapshotHelper::WillStartNewGop(const uint8_t* compressed_frame, size_t len) const {
    if (compressed_frame == nullptr || len == 0) {
        return false;
    }
    switch (type_) {
    case CodecType::H264: {
        bool has_idr = false;
        const bool found = H264NaluParser::ForEachAnnexBNalu(
                compressed_frame, len, [&](const uint8_t* nalu, size_t nalu_len) {
                    if (H264NaluParser::GetFrameNaluType(nalu, nalu_len) ==
                        H264NaluParser::H264NaluType::CodedSliceIDR) {
                        has_idr = true;
                    }
                });
        return found && has_idr;
    }
    case CodecType::HEVC: {
        bool has_irap = false;
        const bool found = H264NaluParser::ForEachAnnexBNalu(
                compressed_frame, len, [&](const uint8_t* nalu, size_t nalu_len) {
                    const HevcNaluParser::HevcNaluType type =
                            HevcNaluParser::GetFrameNaluType(nalu, nalu_len);
                    if (type >= HevcNaluParser::HevcNaluType::BLA_W_LP &&
                        type <= HevcNaluParser::HevcNaluType::CRA_NUT) {
                        has_irap = true;
                    }
                });
        return found && has_irap;
    }
    case CodecType::VP8:
    case CodecType::VP9: {
        const int vpx_type = type_ == CodecType::VP8 ? 8 : 9;
        return VpxFrameParser(vpx_type, compressed_frame, len).IsKeyFrame();
    }
    case CodecType::AV1: {
        bool has_seq_obu = false;
        bool has_frame_obu = false;
        InspectAv1Obus(compressed_frame, len, nullptr, &has_seq_obu, &has_frame_obu);
        return has_frame_obu && VpxFrameParser(1, compressed_frame, len).IsKeyFrame() &&
               (has_seq_obu || HasSps());
    }
    default:
        return false;
    }
}

void MediaSnapshotHelper::SavePacket(const uint8_t* frame, size_t len, uint64_t pts) {
    switch (type_) {
    case CodecType::HEVC:
        SaveHevcPacket(frame, len, pts);
        break;
    case CodecType::H264:
        SaveH264Packet(frame, len, pts);
        break;
    case CodecType::VP8:
    case CodecType::VP9:
    case CodecType::AV1:
        SaveVpxPacket(frame, len, pts);
        break;
    default:
        LOG(ERROR) << "Unknown codec type " << static_cast<int>(type_) << ", cannot save packet";
        break;
    }
}

void MediaSnapshotHelper::SaveVpxPacket(const uint8_t* data, size_t len, uint64_t user_priv) {
    if (data == nullptr || len == 0) {
        return;
    }
    if (type_ == CodecType::AV1) {
        std::vector<uint8_t> seq_obu;
        bool has_seq_obu = false;
        bool has_frame_obu = false;
        InspectAv1Obus(data, len, &seq_obu, &has_seq_obu, &has_frame_obu);
        if (!seq_obu.empty()) {
            snapshot_state_.SaveSps(std::move(seq_obu));
        }
        if (!has_frame_obu) {
            if (!has_seq_obu) {
                snapshot_state_.SavePacket(std::vector<uint8_t>(data, data + len), user_priv);
            }
            return;
        }
        const VpxFrameParser fparser(1, data, len);
        if (fparser.IsKeyFrame() && HasSps()) {
            StartNewGop();
        }
        snapshot_state_.SavePacket(std::vector<uint8_t>(data, data + len), user_priv);
        return;
    }

    const int vpx_type = type_ == CodecType::VP8 ? 8 : 9;
    const VpxFrameParser fparser(vpx_type, data, len);
    VLOG(2) << "found frame type: " << (fparser.IsKeyFrame() ? "KEY" : "NON-KEY") << " frame";
    if (fparser.IsKeyFrame()) {
        StartNewGop();
    }
    const bool save_ok =
            snapshot_state_.SavePacket(std::vector<uint8_t>(data, data + len), user_priv);
    VLOG(2) << (save_ok ? "saved packet" : "duplicate packet, skipped") << "; total is "
            << snapshot_state_.saved_packets_.size();
}

void MediaSnapshotHelper::SaveH264Packet(const uint8_t* frame, size_t len, uint64_t pts) {
    if (frame == nullptr || len == 0) {
        return;
    }
    std::vector<uint8_t> sps_nals;
    std::vector<uint8_t> pps_nals;
    std::vector<uint8_t> other_nals;
    bool has_idr = false;

    const bool found_nalus = H264NaluParser::ForEachAnnexBNalu(
            frame, len, [&](const uint8_t* nalu, size_t nalu_len) {
                const H264NaluParser::H264NaluType type =
                        H264NaluParser::GetFrameNaluType(nalu, nalu_len);
                if (type == H264NaluParser::H264NaluType::SPS) {
                    sps_nals.insert(sps_nals.end(), nalu, nalu + nalu_len);
                } else if (type == H264NaluParser::H264NaluType::PPS) {
                    pps_nals.insert(pps_nals.end(), nalu, nalu + nalu_len);
                } else {
                    if (type == H264NaluParser::H264NaluType::CodedSliceIDR) {
                        has_idr = true;
                    }
                    other_nals.insert(other_nals.end(), nalu, nalu + nalu_len);
                }
            });

    if (!found_nalus) {
        snapshot_state_.SavePacket(std::vector<uint8_t>(frame, frame + len), pts);
        return;
    }

    if (!sps_nals.empty()) {
        snapshot_state_.SaveSps(std::move(sps_nals));
    }
    if (!pps_nals.empty()) {
        snapshot_state_.SavePps(std::move(pps_nals));
    }
    if (!other_nals.empty()) {
        if (has_idr) {
            StartNewGop();
        }
        snapshot_state_.SavePacket(std::move(other_nals), pts);
        VLOG(2) << "saving packet; total is " << snapshot_state_.saved_packets_.size();
    }
}

void MediaSnapshotHelper::SaveHevcPacket(const uint8_t* frame, size_t len, uint64_t pts) {
    if (frame == nullptr || len == 0) {
        return;
    }
    // Parameter sets (VPS/SPS/PPS) are split from slice NALUs even when
    // packed into one Annex-B buffer (e.g. CSD or VPS+SPS+PPS+IDR), so the
    // packet list restarts at every IRAP picture without dropping parameter
    // sets or losing an active GOP when parameter sets are repeated mid-GOP.
    std::vector<uint8_t> vps_nals;
    std::vector<uint8_t> sps_nals;
    std::vector<uint8_t> pps_nals;
    std::vector<uint8_t> other_nals;
    bool has_irap = false;

    const bool found_nalus = H264NaluParser::ForEachAnnexBNalu(
            frame, len, [&](const uint8_t* nalu, size_t nalu_len) {
                const HevcNaluParser::HevcNaluType type =
                        HevcNaluParser::GetFrameNaluType(nalu, nalu_len);
                if (type == HevcNaluParser::HevcNaluType::VPS) {
                    vps_nals.insert(vps_nals.end(), nalu, nalu + nalu_len);
                } else if (type == HevcNaluParser::HevcNaluType::SPS) {
                    sps_nals.insert(sps_nals.end(), nalu, nalu + nalu_len);
                } else if (type == HevcNaluParser::HevcNaluType::PPS) {
                    pps_nals.insert(pps_nals.end(), nalu, nalu + nalu_len);
                } else {
                    if (type >= HevcNaluParser::HevcNaluType::BLA_W_LP &&
                        type <= HevcNaluParser::HevcNaluType::CRA_NUT) {
                        has_irap = true;
                    }
                    other_nals.insert(other_nals.end(), nalu, nalu + nalu_len);
                }
            });

    if (!found_nalus) {
        snapshot_state_.SavePacket(std::vector<uint8_t>(frame, frame + len), pts);
        return;
    }

    if (!vps_nals.empty()) {
        snapshot_state_.SaveVps(std::move(vps_nals));
    }
    if (!sps_nals.empty()) {
        snapshot_state_.SaveSps(std::move(sps_nals));
    }
    if (!pps_nals.empty()) {
        snapshot_state_.SavePps(std::move(pps_nals));
    }
    if (!other_nals.empty()) {
        if (has_irap) {
            StartNewGop();
        }
        snapshot_state_.SavePacket(std::move(other_nals), pts);
        VLOG(2) << "saving packet; total is " << snapshot_state_.saved_packets_.size();
    }
}

void MediaSnapshotHelper::Save(archive::IWriter& w) const {
    VLOG(2) << "saving packets now " << snapshot_state_.saved_packets_.size();
    uint32_t tag = 0;
    switch (type_) {
    case CodecType::HEVC:
        tag = kTagHevc;
        break;
    case CodecType::H264:
        tag = kTagH264;
        break;
    case CodecType::VP8:
        tag = kTagVp8;
        break;
    case CodecType::VP9:
        tag = kTagVp9;
        break;
    case CodecType::AV1:
        tag = kTagAv1;
        break;
    default:
        break;
    }
    w << tag;
    snapshot_state_.Save(w);
}

void MediaSnapshotHelper::Replay(const OneShotDecode& one_shot_decode) {
    const std::vector<uint8_t>& vps = snapshot_state_.vps_;
    const std::vector<uint8_t>& sps = snapshot_state_.sps_;
    const std::vector<uint8_t>& pps = snapshot_state_.pps_;
    if (!vps.empty()) {
        // hevc only
        one_shot_decode(vps.data(), vps.size(), 0);
    }
    if (!sps.empty()) {
        one_shot_decode(sps.data(), sps.size(), 0);
    }
    if (!pps.empty()) {
        one_shot_decode(pps.data(), pps.size(), 0);
    }
    for (size_t i = 0; i < snapshot_state_.saved_packets_.size(); ++i) {
        const MediaSnapshotState::PacketInfo& pkt = snapshot_state_.saved_packets_[i];
        VLOG(2) << "reloading frame " << i << " size " << pkt.data.size();
        one_shot_decode(pkt.data.data(), pkt.data.size(), pkt.pts);
    }
}

absl::Status MediaSnapshotHelper::Load(archive::IReader& r, const OneShotDecode& one_shot_decode) {
    ASSIGN_OR_RETURN(const uint32_t tag, archive::ReadOneValue<uint32_t>(r));
    switch (tag) {
    case kTagHevc:
        type_ = CodecType::HEVC;
        break;
    case kTagH264:
        type_ = CodecType::H264;
        break;
    case kTagVp8:
        type_ = CodecType::VP8;
        break;
    case kTagVp9:
        type_ = CodecType::VP9;
        break;
    case kTagAv1:
        type_ = CodecType::AV1;
        break;
    default:
        return absl::InvalidArgumentError(
                absl::StrCat("Unknown media codec tag in snapshot: ", tag));
    }

    RETURN_IF_ERROR(snapshot_state_.Load(r));

    VLOG(2) << "loaded packets " << snapshot_state_.saved_packets_.size()
            << ", now restore decoder";
    Replay(one_shot_decode);
    return absl::OkStatus();
}

}  // namespace goldfish::media
