// Copyright (C) 2019 The Android Open Source Project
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

// A parser for H.264 bitstream. It will determine which kind of Network
// Abstraction Layer Unit (NALU) we have received from the guest.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace goldfish::media {

// All H.264 frames are structured in the following way:
//
// ===============================================================================
// | start code header | forbidden zero bit | nal_ref_idc | nal_unit_type | data |
// | 3 or 4 bytes      | 1 bit              | 2 bits      | 5 bits        | any  |
// ===============================================================================
//
// - Start code header: either 0x00 00 01 or 0x00 00 00 01. It indicates where
//   each NALU begins, since this is a continuous stream of data.
// - forbidden zero bit: error indicator; 0 means normal, 1 a syntax violation.
// - nal_ref_idc: whether the NALU is a reference field, frame or picture.
// - nal_unit_type: the type of data in the frame, see H264NaluType.
class H264NaluParser {
  public:
    enum class H264NaluType : uint8_t {
        Unspecified0 = 0,
        CodedSliceNonIDR = 1,
        CodedSlicePartitionA = 2,
        CodedSlicePartitionB = 3,
        CodedSlicePartitionC = 4,
        CodedSliceIDR = 5,
        SEI = 6,
        SPS = 7,
        PPS = 8,
        AccessUnitDelimiter = 9,
        EndOfSequence = 10,
        EndOfStream = 11,
        FillerData = 12,
        SPSExtension = 13,
        PrefixNALU = 14,
        SPSSubset = 15,
        Reserved0 = 16,
        Reserved1 = 17,
        Reserved2 = 18,
        CodedSliceAuxiliary = 19,
        CodedSliceExtension = 20,
        CodedSliceExtDepthComponents = 21,
        Reserved3 = 22,
        Reserved4 = 23,
        STAP_A = 24,
        STAP_B = 25,
        MTAP16 = 26,
        MTAP24 = 27,
        FU_A = 28,
        FU_B = 29,
        Unspecified1 = 30,
        Unspecified2 = 31,
        // Not an H.264 nalu type; caps the enum so range checks are simpler.
        Undefined = 32,
    };

    static bool CheckSpsFrame(const uint8_t* frame, size_t size);
    static bool CheckPpsFrame(const uint8_t* frame, size_t size);
    static bool CheckIFrame(const uint8_t* frame, size_t size);

    // Returns the description of the H264NaluType.
    static const std::string& NaluTypeToString(H264NaluType n);

    // Parses `frame` for the NALU type. `size` is the size of `frame`; if
    // `data` is not null it is set to the location after the start code
    // header, i.e. the first byte of `*data` still contains the NALU type in
    // the lower 5 bits.
    static H264NaluType GetFrameNaluType(const uint8_t* frame, size_t size,
                                         const uint8_t** data = nullptr);

    // Finds the position of the next start code header. Returns null if not
    // found, otherwise a pointer to the beginning of the next start code.
    static const uint8_t* GetNextStartCodeHeader(const uint8_t* frame, size_t size);

    // Splits an Annex-B buffer into individual NALUs (each retaining its
    // leading start code). Returns false if no start code is present.
    template <typename Callback>
    static bool ForEachAnnexBNalu(const uint8_t* data, size_t len, Callback&& cb) {
        if (data == nullptr || len == 0) {
            return false;
        }
        const uint8_t* const end = data + len;
        const uint8_t* cur = GetNextStartCodeHeader(data, len);
        if (cur == nullptr) {
            return false;
        }
        while (cur != nullptr) {
            const size_t sc_len = (cur + 3 < end && cur[2] == 0 && cur[3] == 1) ? 4 : 3;
            const uint8_t* search = cur + sc_len;
            const uint8_t* next =
                    search < end ? GetNextStartCodeHeader(search, static_cast<size_t>(end - search))
                                 : nullptr;
            const uint8_t* nalu_end = next != nullptr ? next : end;
            cb(cur, static_cast<size_t>(nalu_end - cur));
            cur = next;
        }
        return true;
    }
};

}  // namespace goldfish::media
