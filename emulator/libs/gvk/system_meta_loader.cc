/* Copyright 2025 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "goldfish/gvk/system_meta_loader.h"

#define VK_NO_PROTOTYPES
#include <vulkan/vk_icd.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_split.h"

#include "android/base/system.h"
#if defined(_WIN32)
#include "android/base/win32_utils.h"
#endif
#include "goldfish/file/file.h"
#include "goldfish/gvk/util/init_pfn.h"
#include "goldfish/gvk/util/log_vk_result.h"
#include "nlohmann/json.hpp"

namespace goldfish::gvk {

using util::LogVkResult;
using util::VkResultToString;

namespace {

constexpr const char* kExpectedManifestFormat =
        R"({"ICD": {"library_path": "<path-to-icd-library>"}})";

std::string GetLastDynamicLibraryError() {
#if defined(_WIN32)
    const DWORD error_code = ::GetLastError();
    if (error_code == 0) {
        return "unknown LoadLibrary error";
    }
    std::string msg = android::base::Win32Utils::getErrorString(error_code);
    while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n' || msg.back() == ' ')) {
        msg.pop_back();
    }
    return msg;
#else
    const char* err = ::dlerror();
    return (err != nullptr && err[0] != '\0') ? std::string(err) : "unknown dlopen error";
#endif
}

std::filesystem::path ResolveIcdLibraryPath(const std::filesystem::path& icd_path) {
    if (icd_path.empty()) {
        LOG(WARNING) << "Failed to load Vulkan ICD: path is empty. Pass a non-empty path to a "
                        "Vulkan ICD shared library or .json manifest.";
        return {};
    }
    if (!absl::EqualsIgnoreCase(icd_path.extension().string(), ".json")) {
        return icd_path;
    }

    if (!android::base::file::exists(icd_path)) {
        LOG(WARNING) << "Failed to read Vulkan ICD manifest '" << icd_path.string()
                     << "': file does not exist. Verify the manifest path and read permissions.";
        return {};
    }
    const auto contents = android::base::file::read_whole_file(icd_path, /*binary=*/false);
    if (!contents.ok()) {
        LOG(WARNING) << "Failed to read Vulkan ICD manifest '" << icd_path.string()
                     << "': file could not be opened or read. Verify the manifest path and read "
                        "permissions.";
        return {};
    }

    const auto manifest = nlohmann::json::parse(*contents, nullptr, /*allow_exceptions=*/false);
    if (manifest.is_discarded()) {
        LOG(WARNING) << "Malformed JSON in Vulkan ICD manifest '" << icd_path.string()
                     << "'. Check JSON syntax (escape Windows backslashes as '\\\\') and ensure it "
                        "matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }
    if (!manifest.is_object()) {
        LOG(WARNING) << "Invalid JSON root in Vulkan ICD manifest '" << icd_path.string()
                     << "': expected a JSON object, got " << manifest.type_name()
                     << ". Ensure it matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }
    const auto icd_it = manifest.find("ICD");
    if (icd_it == manifest.end()) {
        LOG(WARNING) << "Missing 'ICD' object in Vulkan ICD manifest '" << icd_path.string()
                     << "'. Ensure it matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }
    if (!icd_it->is_object()) {
        LOG(WARNING) << "Invalid 'ICD' field in Vulkan ICD manifest '" << icd_path.string()
                     << "': expected a JSON object, got " << icd_it->type_name()
                     << ". Ensure it matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }
    const auto lib_it = icd_it->find("library_path");
    if (lib_it == icd_it->end()) {
        LOG(WARNING) << "Missing 'ICD.library_path' string in Vulkan ICD manifest '"
                     << icd_path.string() << "'. Ensure it matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }
    if (!lib_it->is_string()) {
        LOG(WARNING) << "Invalid 'ICD.library_path' field in Vulkan ICD manifest '"
                     << icd_path.string() << "': expected a JSON string, got "
                     << lib_it->type_name()
                     << ". Ensure it matches the Khronos ICD manifest format "
                     << kExpectedManifestFormat << ".";
        return {};
    }

    const std::string lib_str = lib_it->get<std::string>();
    if (lib_str.empty()) {
        LOG(WARNING) << "Empty 'ICD.library_path' in Vulkan ICD manifest '" << icd_path.string()
                     << "'. Set 'ICD.library_path' to a non-empty path in "
                     << kExpectedManifestFormat << ".";
        return {};
    }

    const std::filesystem::path lib_path(lib_str);
    if (lib_path.is_relative()) {
        const std::filesystem::path sibling = icd_path.parent_path() / lib_path;
        if (lib_path.has_parent_path() || android::base::file::exists(sibling)) {
            return sibling;
        }
    }
    return lib_path;
}

#if defined(_WIN32)
IMetaLoader::Ptr TryLoadFromIcdDirectory(const std::filesystem::path& dir) {
    std::vector<std::filesystem::path> files = android::base::file::scan_dir(dir);
    std::sort(files.begin(), files.end());
    bool found_json_manifest = false;
    for (const std::filesystem::path& file : files) {
        if (!absl::EqualsIgnoreCase(file.extension().string(), ".json")) {
            continue;
        }
        found_json_manifest = true;
        if (IMetaLoader::Ptr loader = SystemMetaLoader::getFromIcd(file)) {
            return loader;
        }
    }
    if (!found_json_manifest) {
        LOG(WARNING) << "No .json Vulkan ICD manifests found in directory '" << dir.string()
                     << "'. Point VK_DRIVER_FILES / VK_ICD_FILENAMES to a directory containing "
                        ".json ICD manifests or directly to an ICD .json manifest or .dll.";
    }
    return nullptr;
}

IMetaLoader::Ptr TryLoadFromIcdEnvList(std::string_view driver_files) {
    constexpr char kEnvListSeparator = ';';
    for (const std::string_view entry_sv :
         absl::StrSplit(driver_files, kEnvListSeparator, absl::SkipEmpty())) {
        const std::filesystem::path entry(entry_sv);
        IMetaLoader::Ptr loader = android::base::file::is_dir(entry)
                                          ? TryLoadFromIcdDirectory(entry)
                                          : SystemMetaLoader::getFromIcd(entry);
        if (loader) {
            return loader;
        }
    }
    return nullptr;
}

IMetaLoader::Ptr TryLoadDirectIcdWhenElevated(const char* custom_search_dir) {
    if (!android::base::System::CurrentProcessHasElevatedPrivileges()) {
        return nullptr;
    }
    for (const std::string_view env_var :
         {"VK_DRIVER_FILES", "VK_ADD_DRIVER_FILES", "VK_ICD_FILENAMES"}) {
        const std::string driver_files = android::base::System::Get()->EnvGet(env_var);
        if (driver_files.empty()) {
            continue;
        }
        if (IMetaLoader::Ptr icd_loader = TryLoadFromIcdEnvList(driver_files)) {
            return icd_loader;
        }
        LOG(WARNING) << "Elevated process failed to load any Vulkan ICD from " << env_var << "='"
                     << driver_files
                     << "'; falling back to remaining ICD environment variables, bundled "
                        "libvulkan_lvp.dll, or vulkan-1.dll. Set "
                     << env_var
                     << " to semicolon-separated paths to readable .json ICD manifests or ICD "
                        ".dlls.";
    }
    if (custom_search_dir == nullptr || custom_search_dir[0] == '\0' ||
        !android::base::System::Get()->EnvGet("VK_LOADER_DRIVERS_DISABLE").empty()) {
        return nullptr;
    }
    const std::filesystem::path lvp_dll =
            std::filesystem::path(custom_search_dir) / "libvulkan_lvp.dll";
    if (!android::base::file::exists(lvp_dll)) {
        return nullptr;
    }
    if (IMetaLoader::Ptr icd_loader = SystemMetaLoader::getFromIcd(lvp_dll)) {
        return icd_loader;
    }
    LOG(WARNING) << "Elevated process failed to load bundled Lavapipe ICD '" << lvp_dll.string()
                 << "'; falling back to vulkan-1.dll, which ignores VK_DRIVER_FILES and "
                    "VK_ICD_FILENAMES in elevated processes and uses host GPU drivers instead of "
                    "Lavapipe.";
    return nullptr;
}
#endif

}  // namespace

uint32_t SystemMetaLoader::enumerateInstanceVersion() const {
    uint32_t api_version = 0;
    const VkResult result = (*pfn_vkEnumerateInstanceVersion)(&api_version);
    if (result != VK_SUCCESS) {
        LogVkResult("vkEnumerateInstanceVersion", result);
        return 0U;
    }

    return api_version;
}

std::vector<VkLayerProperties> SystemMetaLoader::enumerateInstanceLayerProperties() const {
    VkResult result;
    uint32_t property_count = 0;
    result = (*pfn_vkEnumerateInstanceLayerProperties)(&property_count, nullptr);
    if (result != VK_SUCCESS) {
        LogVkResult("vkEnumerateInstanceLayerProperties", result);
        return {};
    }

    if (property_count == 0) {
        return {};
    }

    std::vector<VkLayerProperties> layer_props(property_count);
    result = (*pfn_vkEnumerateInstanceLayerProperties)(&property_count, layer_props.data());
    if (result != VK_SUCCESS) {
        LogVkResult("vkEnumerateInstanceLayerProperties", result);
        return {};
    }

    return layer_props;
}

std::vector<VkExtensionProperties> SystemMetaLoader::enumerateInstanceExtensionProperties(
        const char* layer_name) const {
    VkResult result;
    uint32_t property_count = 0;
    result = (*pfn_vkEnumerateInstanceExtensionProperties)(layer_name, &property_count, nullptr);
    if (result != VK_SUCCESS) {
        LogVkResult("vkEnumerateInstanceExtensionProperties", result);
        return {};
    }

    if (property_count == 0) {
        return {};
    }

    std::vector<VkExtensionProperties> ext_props(property_count);
    result = (*pfn_vkEnumerateInstanceExtensionProperties)(layer_name, &property_count,
                                                           ext_props.data());
    if (result != VK_SUCCESS) {
        LogVkResult("vkEnumerateInstanceExtensionProperties", result);
        return {};
    }

    return ext_props;
}

VkInstance SystemMetaLoader::createInstance(const VkInstanceCreateInfo& create_info) const {
    VkInstance instance = nullptr;
    const VkResult result = (*pfn_vkCreateInstance)(&create_info, nullptr, &instance);
    if (result != VK_SUCCESS) {
        LogVkResult("vkCreateInstance", result);
        return VK_NULL_HANDLE;
    }

    return instance;
}

PFN_vkGetInstanceProcAddr SystemMetaLoader::getInstanceProcAddr() const {
    return pfn_vkGetInstanceProcAddr;
}

IMetaLoader::Ptr SystemMetaLoader::getFromIcd(const std::filesystem::path& icd_path) {
    const std::filesystem::path library_path = ResolveIcdLibraryPath(icd_path);
    if (library_path.empty()) {
        return nullptr;
    }

    os::DynamicLibrary lib(library_path);
    if (!lib.ok()) {
        const std::string os_error = GetLastDynamicLibraryError();
        if (icd_path == library_path) {
            LOG(WARNING) << "Failed to load Vulkan ICD library '" << library_path.string()
                         << "': " << os_error
                         << ". Verify that the library exists, its dependent runtime DLLs are "
                            "present, and its target architecture matches the process.";
        } else {
            LOG(WARNING) << "Failed to load Vulkan ICD library '" << library_path.string()
                         << "' (from manifest '" << icd_path.string() << "'): " << os_error
                         << ". Verify that the library exists, its dependent runtime DLLs are "
                            "present, and its target architecture matches the process.";
        }
        return nullptr;
    }

    const auto icd_gipa =
            reinterpret_cast<PFN_vk_icdGetInstanceProcAddr>(lib["vk_icdGetInstanceProcAddr"]);
    if (icd_gipa == nullptr) {
        LOG(WARNING) << "Vulkan ICD library '" << library_path.string()
                     << "' does not export 'vk_icdGetInstanceProcAddr', the required Vulkan ICD "
                        "driver entry point. Verify that the path points to a Vulkan driver ICD "
                        "shared library rather than the Vulkan loader (vulkan-1.dll / libvulkan).";
        return nullptr;
    }

    const auto negotiate = reinterpret_cast<PFN_vk_icdNegotiateLoaderICDInterfaceVersion>(
            lib["vk_icdNegotiateLoaderICDInterfaceVersion"]);
    if (negotiate != nullptr) {
        constexpr uint32_t kRequestedIcdVersion = 5U;
        uint32_t icd_version = kRequestedIcdVersion;
        const VkResult res = negotiate(&icd_version);
        if (res != VK_SUCCESS) {
            const char* res_str = VkResultToString(res);
            LOG(WARNING) << "Failed to negotiate Vulkan loader-ICD interface version with '"
                         << library_path.string()
                         << "': vk_icdNegotiateLoaderICDInterfaceVersion(requested="
                         << kRequestedIcdVersion << ", returned=" << icd_version << ") failed with "
                         << (res_str != nullptr ? res_str : "VkResult") << " (" << res
                         << "). Verify that the Vulkan ICD driver supports the Khronos loader-ICD "
                            "interface.";
            return nullptr;
        }
    }

    auto loader = std::make_shared<SystemMetaLoader>(Private());
    const auto get_pfn = [icd_gipa](const char* name) -> void* {
        if (void* pfn = reinterpret_cast<void*>(icd_gipa(VK_NULL_HANDLE, name))) {
            return pfn;
        }
        if (std::strcmp(name, "vkGetInstanceProcAddr") == 0) {
            return reinterpret_cast<void*>(icd_gipa);
        }
        return nullptr;
    };
    const char* missing_fn = nullptr;
    if (!loader->initPFNs(get_pfn, library_path.string().c_str(), &missing_fn)) {
        LOG(WARNING) << "Failed to initialize pre-instance entry points from Vulkan ICD '"
                     << library_path.string() << "': required Vulkan entry point '"
                     << (missing_fn != nullptr ? missing_fn : "<unknown>")
                     << "' returned null from vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, ...). "
                        "Verify that the ICD implements pre-instance Vulkan entry points.";
        return nullptr;
    }

    loader->library_ = std::move(lib);
    return loader;
}

IMetaLoader::Ptr SystemMetaLoader::get(const char* custom_search_dir) {
#if defined(_WIN32)
    // On Windows, Khronos vulkan-1.dll's is_high_integrity() check ignores
    // VK_DRIVER_FILES, VK_ADD_DRIVER_FILES, and VK_ICD_FILENAMES when the
    // process runs elevated (b/446119531). Load the configured ICD directly.
    if (IMetaLoader::Ptr icd_loader = TryLoadDirectIcdWhenElevated(custom_search_dir)) {
        return icd_loader;
    }
#endif

    static const char* const kSearchPaths[] = {
#if defined(__linux__)
        "libvulkan.so.1",
        "libvulkan.so",
#elif defined(__APPLE__)
        "libvulkan.dylib",         "libvulkan.1.dylib",           "libMoltenVK.dylib",
        "vulkan.framework/vulkan", "MoltenVK.framework/MoltenVK",
#elif defined(_WIN32)
        "vulkan-1.dll",
#else
#error unknown OS
#endif
    };

    std::shared_ptr<SystemMetaLoader> loader;
    auto try_load = [&loader](const std::filesystem::path& path) -> bool {
        os::DynamicLibrary lib(path);
        if (lib.ok()) {
            if (!loader) {
                loader = std::make_shared<SystemMetaLoader>(Private());
            }

            if (loader->initPFNs([&lib](const char* name) { return lib[name]; },
                                 path.string().c_str())) {
                loader->library_ = std::move(lib);
                return true;
            }
        }
        return false;
    };

    const bool has_custom_dir = custom_search_dir != nullptr && custom_search_dir[0] != '\0';
    if (has_custom_dir) {
        const std::filesystem::path base_dir(custom_search_dir);
        for (const char* path : kSearchPaths) {
            if (try_load(base_dir / path)) {
                return loader;
            }
        }
    }

    for (const char* path : kSearchPaths) {
        if (try_load(path)) {
            return loader;
        }
    }

    LOG(ERROR) << "Can't find a Vulkan implementation: searched candidate libraries ["
               << absl::StrJoin(kSearchPaths, ", ") << "] in "
               << (has_custom_dir ? absl::StrCat("custom_search_dir='", custom_search_dir, "' and ")
                                  : "")
               << "system library paths. Verify the bundled lib64/vulkan directory or install a "
                  "host Vulkan runtime/driver.";
    return nullptr;
}

bool SystemMetaLoader::initPFNs(const util::GetPFN& getPFN, const char* from,
                                const char** missing_fn_name) {
    if (missing_fn_name != nullptr) {
        *missing_fn_name = nullptr;
#define INIT_1_PFN_QUIET(F)                                      \
    ((pfn_##F = reinterpret_cast<decltype(pfn_##F)>(getPFN(#F))) \
             ? true                                              \
             : ((*missing_fn_name = #F), false)) &&
        return GOLDFISH_GVK_SystemMetaLoader_FUNC_LIST(INIT_1_PFN_QUIET) true;
#undef INIT_1_PFN_QUIET
    }
#define INIT_1_PFN(F) util::initPFN(pfn_##F, getPFN, #F, from) &&
    return GOLDFISH_GVK_SystemMetaLoader_FUNC_LIST(INIT_1_PFN) true;
#undef INIT_1_PFN
}

}  // namespace goldfish::gvk
