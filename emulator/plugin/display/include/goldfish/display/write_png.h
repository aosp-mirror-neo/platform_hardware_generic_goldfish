/* Copyright (C) 2026 The Android Open Source Project
**
** This software is licensed under the terms of the GNU General Public
** License version 2, as published by the Free Software Foundation, and
** may be copied, distributed, and modified under those terms.
**
** This program is distributed in the hope that it will be useful,
** but WITHOUT ANY WARRANTY; without even the implied warranty of
** MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
** GNU General Public License for more details.
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace goldfish::display {
// NOLINTBEGIN
// Encodes an RGB24 (n_channels == 3) or RGBA8888 (n_channels == 4) pixel buffer into `out`.
// Clears `out` before writing (and on error) while retaining existing capacity.
bool write_png(unsigned int n_channels, unsigned int width, unsigned int height, const void* pixels,
               std::vector<uint8_t>& out);

// Encodes an RGB24 (n_channels == 3) or RGBA8888 (n_channels == 4) pixel buffer directly into
// `out`. Clears `out` before writing (and on error) while retaining existing capacity.
bool write_png(unsigned int n_channels, unsigned int width, unsigned int height, const void* pixels,
               std::string& out);
// NOLINTEND
}  // namespace goldfish::display
