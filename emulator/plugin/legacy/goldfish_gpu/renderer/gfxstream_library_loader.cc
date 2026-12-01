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

#include "goldfish/legacy/goldfish_gpu/renderer/gfxstream_library_loader.h"

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>

#include <system_error>
#else
#include <dlfcn.h>
#endif

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/synchronization/mutex.h"

#include "goldfish/file/file.h"

namespace goldfish::legacy {
namespace {

// Text of the OS loader's last error, for the DynamicLibrary that was just
// constructed (goldfish::os::DynamicLibrary only exposes ok()).
std::string LastDynamicLoaderError() {
#if defined(_WIN32)
    const DWORD code = ::GetLastError();
    char* buffer = nullptr;
    const DWORD len =
            ::FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                     FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, 0, reinterpret_cast<char*>(&buffer), 0, nullptr);
    std::string text = (len > 0 && buffer != nullptr) ? std::string(buffer, len) : std::string();
    if (buffer != nullptr) {
        ::LocalFree(buffer);
    }
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n' || text.back() == ' ')) {
        text.pop_back();
    }
    return absl::StrCat("error ", code, text.empty() ? "" : ": ", text);
#else
    const char* err = ::dlerror();
    return err != nullptr ? std::string(err) : std::string("dlopen failed");
#endif
}

// TODO(b/520445586): Consolidate ANDROID_EMU_VK_ICD -> VK_DRIVER_FILES /
// VK_ICD_FILENAMES and MVK_CONFIG_* setup into gfxstream's initIcdPaths() by
// invoking it from FrameBuffer::Impl::Create() even when features.Vulkan is
// disabled, then remove the duplicated ICD/MoltenVK logic here.
std::string_view BundledIcdJsonFilename(SelectedRenderer selected_renderer,
                                        std::string_view vk_icd) {
    if (selected_renderer != SELECTED_RENDERER_HOST) {
        return "lvp_icd.json";
    }
    if (vk_icd == "kosmickrisp") {
        return "libkosmickrisp_icd.json";
    }
    if (vk_icd == "moltenvk") {
        return "MoltenVK_icd.json";
    }
    if (vk_icd == "lavapipe") {
        return "lvp_icd.json";
    }
    return {};
}

// Mirrors gfxstream's initIcdPaths() MoltenVK configuration so ANGLE-on-Vulkan
// gets the same workarounds (e.g., b/364055067) even when features.Vulkan is
// disabled and initIcdPaths() does not run.
void ApplyMoltenVkDefaults(android::base::System* system) {
    const char* log_level = (system->EnvGet("ANDROID_EMUGL_VERBOSE") == "1") ? "4" : "1";
    const std::array<std::pair<const char*, const char*>, 4> defaults = {{
        {"MVK_CONFIG_LOG_LEVEL", log_level},
        {"MVK_CONFIG_VK_SEMAPHORE_SUPPORT_STYLE", "0"},
        {"MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "0"},
        {"MVK_CONFIG_USE_MTLHEAP", "1"},
    }};
    for (const auto& [name, value] : defaults) {
        if (system->EnvGet(name).empty()) {
            system->EnvSet(name, value);
        }
    }
}

}  // namespace

const char* GfxstreamLibraryName() {
#if defined(_WIN32)
    return "gfxstream_backend.dll";
#elif defined(__APPLE__)
    return "libgfxstream_backend.dylib";
#else
    return "libgfxstream_backend.so";
#endif
}

std::filesystem::path CurrentModuleDirectory() {
#if defined(_WIN32)
    HMODULE module = nullptr;
    if (!::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                      GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(&CurrentModuleDirectory), &module)) {
        return {};
    }
    wchar_t wpath[4096];
    const DWORD len = ::GetModuleFileNameW(module, wpath, 4096);
    if (len == 0 || len >= 4096) {
        return {};
    }
    return std::filesystem::path(std::wstring(wpath, len)).parent_path();
#else
    Dl_info info = {};
    if (::dladdr(reinterpret_cast<const void*>(&CurrentModuleDirectory), &info) == 0 ||
        info.dli_fname == nullptr) {
        return {};
    }
    return std::filesystem::path(info.dli_fname).parent_path();
#endif
}

std::vector<std::filesystem::path> GfxstreamLibraryCandidates(
        std::string_view lib_dir, const std::filesystem::path& plugin_dir) {
    std::vector<std::filesystem::path> candidates;
    const std::filesystem::path lib_dir_path{std::string(lib_dir)};
    if (!lib_dir.empty()) {
        candidates.emplace_back(lib_dir_path / GfxstreamLibraryName());
    }
    if (!plugin_dir.empty() && plugin_dir != lib_dir_path) {
        candidates.emplace_back(plugin_dir / GfxstreamLibraryName());
    }
    if (lib_dir.empty()) {
        candidates.emplace_back(GfxstreamLibraryName());
    }
    return candidates;
}

void ApplyRendererEnvDefaults(android::base::System* system, SelectedRenderer selected_renderer,
                              const std::filesystem::path& plugin_dir) {
#if defined(__linux__)
    if (system->EnvGet("EGL_PLATFORM").empty()) {
        system->EnvSet("EGL_PLATFORM", "surfaceless");
    }
    if (system->EnvGet("LIBGL_ALWAYS_SOFTWARE").empty()) {
        system->EnvSet("LIBGL_ALWAYS_SOFTWARE", "1");
    }
#endif
    const std::string vk_icd = system->EnvGet("ANDROID_EMU_VK_ICD");
    if (selected_renderer == SELECTED_RENDERER_HOST && vk_icd == "moltenvk") {
        ApplyMoltenVkDefaults(system);
    }
    if (!system->EnvGet("VK_DRIVER_FILES").empty() || !system->EnvGet("VK_ICD_FILENAMES").empty()) {
        return;
    }
    const std::string_view icd_filename = BundledIcdJsonFilename(selected_renderer, vk_icd);
    if (icd_filename.empty()) {
        if (selected_renderer == SELECTED_RENDERER_HOST && !vk_icd.empty()) {
            LOG(WARNING) << "goldfish_gpu: unrecognized ANDROID_EMU_VK_ICD '" << vk_icd
                         << "' (expected 'kosmickrisp', 'moltenvk', 'lavapipe', or empty for the "
                            "system host driver); leaving VK_DRIVER_FILES / VK_ICD_FILENAMES unset "
                            "(set VK_DRIVER_FILES directly for a custom manifest)";
        }
        return;
    }
    std::vector<std::filesystem::path> roots;
    const std::string lib_dir = system->EnvGet("ANDROID_EMULATOR_LIBRARY_DIR");
    if (!lib_dir.empty()) {
        roots.emplace_back(lib_dir);
    }
    const std::string launcher_dir = system->EnvGet("ANDROID_EMULATOR_LAUNCHER_DIR");
    if (!launcher_dir.empty()) {
        roots.push_back(std::filesystem::path(launcher_dir) / "lib64");
    }
    if (!plugin_dir.empty()) {
        roots.push_back(plugin_dir);
    }
    const std::filesystem::path icd_file(icd_filename);
    for (const std::filesystem::path& raw_root : roots) {
        std::filesystem::path root = raw_root;
        if (root.is_relative()) {
#if defined(_WIN32)
            // Collapse `..` lexically against CWD before touching Win32 file
            // APIs so deep working directories + relative roots do not trip
            // Windows MAX_PATH (260) on the un-normalized path.
            if (!root.has_root_path()) {
                std::error_code ec;
                if (const std::filesystem::path cwd = std::filesystem::current_path(ec); !ec) {
                    root = (cwd / root).lexically_normal();
                }
            }
#endif
            if (root.is_relative()) {
                if (const absl::StatusOr<std::filesystem::path> abs_root =
                            android::base::file::make_absolute(root);
                    abs_root.ok()) {
#if defined(_WIN32)
                    root = abs_root->lexically_normal();
#else
                    root = *abs_root;
#endif
                }
            }
        }
        for (const std::filesystem::path& candidate :
             {root / "vulkan" / icd_file, root / icd_file}) {
            if (android::base::file::is_file(candidate)) {
                const std::string icd_path = candidate.string();
                system->EnvSet("VK_DRIVER_FILES", icd_path);
                system->EnvSet("VK_ICD_FILENAMES", icd_path);
                return;
            }
        }
    }
    std::vector<std::string> searched_roots;
    searched_roots.reserve(roots.size());
    for (const std::filesystem::path& root : roots) {
        searched_roots.push_back(root.string());
    }
    LOG(WARNING) << "goldfish_gpu: bundled Vulkan ICD manifest '" << icd_filename
                 << "' not found under ["
                 << (searched_roots.empty() ? "<none>" : absl::StrJoin(searched_roots, ", "))
                 << "]; leaving VK_DRIVER_FILES / VK_ICD_FILENAMES unset (set "
                    "ANDROID_EMULATOR_LIBRARY_DIR or VK_DRIVER_FILES)";
}

absl::StatusOr<gfxstream::RenderLibPtr> GfxstreamLibraryLoader::Load(std::string_view lib_dir) {
    const std::vector<std::filesystem::path> candidates =
            GfxstreamLibraryCandidates(lib_dir, CurrentModuleDirectory());

    absl::MutexLock lock(&mu_);
    if (!library_.ok()) {
        std::vector<std::string> errors;
        for (const std::filesystem::path& candidate : candidates) {
            goldfish::os::DynamicLibrary library(candidate);
            if (library.ok()) {
                library_ = std::move(library);
                path_ = candidate;
                break;
            }
            errors.push_back(absl::StrCat(candidate.string(), ": ", LastDynamicLoaderError()));
        }
        if (!library_.ok()) {
            return absl::NotFoundError(absl::StrCat(
                    "failed to load ", GfxstreamLibraryName(), " (ANDROID_EMULATOR_LIBRARY_DIR=",
                    lib_dir.empty() ? "<unset>" : lib_dir, "): ", absl::StrJoin(errors, "; ")));
        }
    }
    const std::string path = path_.string();
    using InitLibraryFn = gfxstream::RenderLibPtr (*)();
    auto init_library = reinterpret_cast<InitLibraryFn>(library_["initLibrary"]);
    if (init_library == nullptr) {
        return absl::InternalError(absl::StrCat("symbol 'initLibrary' not found in '", path, "'"));
    }
    gfxstream::RenderLibPtr render_lib = init_library();
    if (!render_lib) {
        return absl::InternalError(
                absl::StrCat("initLibrary() returned nullptr from '", path, "'"));
    }
    return render_lib;
}

std::filesystem::path GfxstreamLibraryLoader::LoadedPath() const {
    absl::MutexLock lock(&mu_);
    return path_;
}

}  // namespace goldfish::legacy
