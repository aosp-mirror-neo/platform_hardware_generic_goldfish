// Copyright 2026 The Android Open Source Project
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

#include "goldfish/legacy/common/fake_qemu_file.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

extern "C" size_t qemu_get_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, uint8_t* buf, size_t size) {
    if (f == nullptr || buf == nullptr || size == 0) {
        return 0;
    }
    const size_t n = std::min(size, f->archive.Size());
    if (n > 0 && !f->archive.Read(buf, n).ok()) {
        return 0;
    }
    return n;
}

extern "C" void qemu_put_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, const uint8_t* buf, size_t size) {
    if (f != nullptr && buf != nullptr && size > 0) {
        f->archive.Write(buf, size);
    }
}
