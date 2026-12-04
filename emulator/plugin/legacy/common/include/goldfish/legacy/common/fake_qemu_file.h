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

#pragma once

#include <cstddef>
#include <cstdint>

#include "goldfish/archive/deque_archive.h"

struct QEMUFile {
    goldfish::archive::DequeArchive archive;
};

extern "C" {
size_t qemu_get_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, uint8_t* buf, size_t size);
void qemu_put_buffer(  // NOLINT(readability-identifier-naming)
        QEMUFile* f, const uint8_t* buf, size_t size);
}  // extern "C"
