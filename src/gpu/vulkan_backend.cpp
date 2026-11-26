#include "gpu/vulkan_backend.h"

#include "gpu/fxaa_spirv.h"
#include "gpu/perf_stats.h"
#include "runtime/log.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace wakfu {

namespace {

uint64_t make_edram_key(uint32_t tiles, uint32_t w, uint32_t h) noexcept {
    return (static_cast<uint64_t>(tiles & 0xFFFFU) << 32) |
           (static_cast<uint64_t>(w & 0xFFFFU) << 16) |
           static_cast<uint64_t>(h & 0xFFFFU);
}

VkSamplerAddressMode map_clamp_mode(uint32_t code2) noexcept {
    switch (code2 & 0x3U) {
    case 0U: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 1U: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 2U: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    case 3U: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

uint32_t encode_xenos_clamp_2bit(uint32_t xenos_clamp) noexcept {
    switch (xenos_clamp & 0x7U) {
    case 0U: return 0U;  // kRepeat
    case 1U: return 1U;  // kMirroredRepeat
    case 2U:             // kClampToEdge
    case 3U:             // kMirrorClampToEdge
    case 4U:             // kClampToHalfway
    case 5U: return 2U;  // kMirrorClampToHalfway
    case 6U:             // kClampToBorder
    case 7U: return 3U;  // kMirrorClampToBorder
    default: return 2U;
    }
}

void hash_combine(size_t& seed, size_t val) noexcept {
    seed ^= val + 0x9E3779B97F4A7C15ULL + (seed << 6) + (seed >> 2);
}

VkRect2D compute_aspect_16_9_rect(uint32_t dst_w, uint32_t dst_h) noexcept {
    if (dst_w == 0U || dst_h == 0U) {
        return VkRect2D{{0, 0}, {1U, 1U}};
    }
    const uint64_t lhs = static_cast<uint64_t>(dst_w) * 9ULL;
    const uint64_t rhs = static_cast<uint64_t>(dst_h) * 16ULL;
    if (lhs > rhs) {
        uint32_t fit_w = static_cast<uint32_t>(std::lround((static_cast<double>(dst_h) * 16.0) / 9.0));
        fit_w = std::clamp(fit_w, 1U, dst_w);
        const int32_t ox = static_cast<int32_t>((dst_w - fit_w) / 2U);
        return VkRect2D{{ox, 0}, {fit_w, dst_h}};
    }
    if (lhs < rhs) {
        uint32_t fit_h = static_cast<uint32_t>(std::lround((static_cast<double>(dst_w) * 9.0) / 16.0));
        fit_h = std::clamp(fit_h, 1U, dst_h);
        const int32_t oy = static_cast<int32_t>((dst_h - fit_h) / 2U);
        return VkRect2D{{0, oy}, {dst_w, fit_h}};
    }
    return VkRect2D{{0, 0}, {dst_w, dst_h}};
}

}  // namespace

size_t PipelineKeyHash::operator()(const PipelineKey& k) const noexcept {
    size_t h = std::hash<const void*>{}(k.vs);
    hash_combine(h, std::hash<const void*>{}(k.ps));
    hash_combine(h, std::hash<uint32_t>{}(k.spec_constants));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.topology)));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.cull_mode)));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.front_face)));
    hash_combine(h, std::hash<uint32_t>{}((k.depth_test ? 1U : 0U) | (k.depth_write ? 2U : 0U) |
                                          (k.blend_enable ? 4U : 0U) |
                                          (k.has_depth_attachment ? 8U : 0U) |
                                          (k.stencil_enable ? 16U : 0U)));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.depth_compare)));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.src_color) |
                                          (static_cast<uint32_t>(k.dst_color) << 6) |
                                          (static_cast<uint32_t>(k.color_op) << 12) |
                                          (static_cast<uint32_t>(k.src_alpha) << 16) |
                                          (static_cast<uint32_t>(k.dst_alpha) << 22) |
                                          (static_cast<uint32_t>(k.color_write_mask) << 28)));
    hash_combine(h, std::hash<uint32_t>{}(static_cast<uint32_t>(k.color_attachment_count) |
                                          (static_cast<uint32_t>(k.alpha_op) << 8)));
    return h;
}

VKAPI_ATTR VkBool32 VKAPI_CALL VulkanBackend::debug_callback(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT /*type*/,
    const VkDebugUtilsMessengerCallbackDataEXT* data,
    void* user_data) {
    auto* self = static_cast<VulkanBackend*>(user_data);
    if (!self || !data || !data->pMessage) {
        return VK_FALSE;
    }
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        self->validation_errors_.fetch_add(1, std::memory_order_relaxed);
    } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
        self->validation_warnings_.fetch_add(1, std::memory_order_relaxed);
    } else {
        return VK_FALSE;
    }

    const uint32_t logged = self->validation_log_count_.fetch_add(1, std::memory_order_relaxed);
    if (logged < 12) {
        log::warn("[VK-VAL] %s: %s",
                  data->pMessageIdName ? data->pMessageIdName : "msg",
                  data->pMessage);
    }
    return VK_FALSE;
}

VulkanBackend::~VulkanBackend() {
    shutdown();
}

bool VulkanBackend::initialize(HWND hwnd,
                               HINSTANCE hinstance,
                               uint32_t width,
                               uint32_t height,
                               GuestMemory* mem,
                               bool enable_validation,
                               const VulkanOptions& opts) {
    if (initialized_) {
        return true;
    }
    hwnd_ = hwnd;
    opts_ = opts;
    show_fps_.store(opts.show_fps, std::memory_order_release);
    fps_hud_time_init_ = false;
    fps_hud_has_pixels_ = false;
    fps_frames_accum_ = 0U;
    fps_display_val_ = 0U;
    fps_ms_val_ = 0.0f;
    minimized_.store(width == 0U || height == 0U, std::memory_order_relaxed);
    pending_w_ = width ? width : 1280U;
    pending_h_ = height ? height : 720U;
    validation_errors_.store(0, std::memory_order_release);
    validation_warnings_.store(0, std::memory_order_release);
    validation_log_count_.store(0, std::memory_order_release);

    if (!create_instance(enable_validation)) {
        return false;
    }
    if (!create_surface_and_device(hwnd, hinstance)) {
        shutdown();
        return false;
    }
    if (!create_swapchain(pending_w_, pending_h_)) {
        shutdown();
        return false;
    }
    if (!create_descriptors_and_defaults()) {
        shutdown();
        return false;
    }
    if (opts_.fxaa && !create_fxaa_resources()) {
        shutdown();
        return false;
    }
    if (!create_frame_resources()) {
        shutdown();
        return false;
    }

    texture_cache_.initialize(this, mem);
    initialized_ = true;
    return true;
}

void VulkanBackend::shutdown() {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
    }

    texture_cache_.shutdown();
    destroy_fxaa_resources();
    if (fps_hud_image_ != VK_NULL_HANDLE) {
        vkDestroyImage(device_, fps_hud_image_, nullptr);
        fps_hud_image_ = VK_NULL_HANDLE;
    }
    if (fps_hud_memory_ != VK_NULL_HANDLE) {
        vkFreeMemory(device_, fps_hud_memory_, nullptr);
        fps_hud_memory_ = VK_NULL_HANDLE;
    }
    fps_hud_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    fps_hud_has_pixels_ = false;
    fps_hud_time_init_ = false;

    for (auto& [k, ed] : edram_colors_) {
        if (ed.view != VK_NULL_HANDLE) vkDestroyImageView(device_, ed.view, nullptr);
        if (ed.image != VK_NULL_HANDLE) vkDestroyImage(device_, ed.image, nullptr);
        if (ed.memory != VK_NULL_HANDLE) vkFreeMemory(device_, ed.memory, nullptr);
    }
    edram_colors_.clear();

    for (auto& [k, ed] : edram_depths_) {
        if (ed.view != VK_NULL_HANDLE) vkDestroyImageView(device_, ed.view, nullptr);
        if (ed.image != VK_NULL_HANDLE) vkDestroyImage(device_, ed.image, nullptr);
        if (ed.memory != VK_NULL_HANDLE) vkFreeMemory(device_, ed.memory, nullptr);
    }
    edram_depths_.clear();

    for (auto& [k, pipe] : pipelines_) {
        if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(device_, pipe, nullptr);
    }
    pipelines_.clear();

    for (auto& [k, mod] : shader_modules_) {
        if (mod != VK_NULL_HANDLE) vkDestroyShaderModule(device_, mod, nullptr);
    }
    shader_modules_.clear();

    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        auto& f = frames_[i];
        for (auto& db : f.deferred_buffers) {
            if (db.buf != VK_NULL_HANDLE) vkDestroyBuffer(device_, db.buf, nullptr);
            if (db.mem != VK_NULL_HANDLE) vkFreeMemory(device_, db.mem, nullptr);
        }
        f.deferred_buffers.clear();
        if (f.upload_mapped && f.upload_mem != VK_NULL_HANDLE) {
            vkUnmapMemory(device_, f.upload_mem);
            f.upload_mapped = nullptr;
        }
        if (f.upload_buf != VK_NULL_HANDLE) vkDestroyBuffer(device_, f.upload_buf, nullptr);
        if (f.upload_mem != VK_NULL_HANDLE) vkFreeMemory(device_, f.upload_mem, nullptr);
        if (f.image_available != VK_NULL_HANDLE) vkDestroySemaphore(device_, f.image_available, nullptr);
        if (f.in_flight != VK_NULL_HANDLE) vkDestroyFence(device_, f.in_flight, nullptr);
        if (f.cmd_pool != VK_NULL_HANDLE) vkDestroyCommandPool(device_, f.cmd_pool, nullptr);
        f = FrameSync{};
    }

    if (readback_mapped_ && readback_mem_ != VK_NULL_HANDLE) {
        vkUnmapMemory(device_, readback_mem_);
        readback_mapped_ = nullptr;
    }
    if (readback_buf_ != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, readback_buf_, nullptr);
        readback_buf_ = VK_NULL_HANDLE;
    }
    if (readback_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(device_, readback_mem_, nullptr);
        readback_mem_ = VK_NULL_HANDLE;
    }
    readback_cap_ = 0;

    for (auto& dt : dummy_textures_) {
        if (dt.view != VK_NULL_HANDLE) vkDestroyImageView(device_, dt.view, nullptr);
        if (dt.image != VK_NULL_HANDLE) vkDestroyImage(device_, dt.image, nullptr);
        if (dt.mem != VK_NULL_HANDLE) vkFreeMemory(device_, dt.mem, nullptr);
        dt = DummyTex{};
    }
    if (dummy_ssbo_ != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, dummy_ssbo_, nullptr);
        dummy_ssbo_ = VK_NULL_HANDLE;
    }
    if (dummy_ssbo_mem_ != VK_NULL_HANDLE) {
        vkFreeMemory(device_, dummy_ssbo_mem_, nullptr);
        dummy_ssbo_mem_ = VK_NULL_HANDLE;
    }
    for (auto& samp : samplers_) {
        if (samp != VK_NULL_HANDLE) {
            vkDestroySampler(device_, samp, nullptr);
            samp = VK_NULL_HANDLE;
        }
    }
    if (pipeline_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(device_, pipeline_layout_, nullptr);
        pipeline_layout_ = VK_NULL_HANDLE;
    }
    for (auto& sl : set_layouts_) {
        if (sl != VK_NULL_HANDLE) {
            vkDestroyDescriptorSetLayout(device_, sl, nullptr);
            sl = VK_NULL_HANDLE;
        }
    }
    if (descriptor_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(device_, descriptor_pool_, nullptr);
        descriptor_pool_ = VK_NULL_HANDLE;
    }

    destroy_swapchain();

    if (device_ != VK_NULL_HANDLE) {
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
    }
    if (surface_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }

    if (validation_enabled_) {
        log::info("Vulkan validation summary: errors=%llu, warnings=%llu",
                  static_cast<unsigned long long>(validation_errors()),
                  static_cast<unsigned long long>(validation_warnings()));
        validation_enabled_ = false;
    }

    if (debug_messenger_ != VK_NULL_HANDLE && instance_ != VK_NULL_HANDLE) {
        auto fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance_, "vkDestroyDebugUtilsMessengerEXT"));
        if (fn) {
            fn(instance_, debug_messenger_, nullptr);
        }
        debug_messenger_ = VK_NULL_HANDLE;
    }
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }

    initialized_ = false;
    frame_active_ = false;
    in_rendering_ = false;
    active_color_ = nullptr;
    active_depth_ = nullptr;
    last_color_target_ = nullptr;
}

bool VulkanBackend::create_instance(bool enable_validation) {
    uint32_t layer_cnt = 0;
    vkEnumerateInstanceLayerProperties(&layer_cnt, nullptr);
    std::vector<VkLayerProperties> layers(layer_cnt);
    vkEnumerateInstanceLayerProperties(&layer_cnt, layers.data());

    uint32_t ext_cnt = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &ext_cnt, nullptr);
    std::vector<VkExtensionProperties> exts(ext_cnt);
    vkEnumerateInstanceExtensionProperties(nullptr, &ext_cnt, exts.data());

    auto has_layer = [&](const char* name) {
        for (const auto& l : layers) {
            if (std::strcmp(l.layerName, name) == 0) return true;
        }
        return false;
    };
    auto has_ext = [&](const char* name) {
        for (const auto& e : exts) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    std::vector<const char*> req_exts = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
    };
    std::vector<const char*> req_layers;

    if (enable_validation && has_layer("VK_LAYER_KHRONOS_validation") &&
        has_ext(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
        req_layers.push_back("VK_LAYER_KHRONOS_validation");
        req_exts.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        validation_enabled_ = true;
    } else {
        if (enable_validation) {
            log::warn("Vulkan validation requested, but VK_LAYER_KHRONOS_validation is unavailable");
        }
        validation_enabled_ = false;
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "wakfu-recomp";
    app.applicationVersion = VK_MAKE_VERSION(0, 5, 0);
    app.pEngineName = "wakfu-recomp";
    app.engineVersion = VK_MAKE_VERSION(0, 5, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    VkDebugUtilsMessengerCreateInfoEXT dbg_ci{};
    dbg_ci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
    dbg_ci.messageSeverity =
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    dbg_ci.messageType =
        VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
        VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    dbg_ci.pfnUserCallback = &VulkanBackend::debug_callback;
    dbg_ci.pUserData = this;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = static_cast<uint32_t>(req_layers.size());
    ici.ppEnabledLayerNames = req_layers.data();
    ici.enabledExtensionCount = static_cast<uint32_t>(req_exts.size());
    ici.ppEnabledExtensionNames = req_exts.data();
    if (validation_enabled_) {
        ici.pNext = &dbg_ci;
    }

    const VkResult res = vkCreateInstance(&ici, nullptr, &instance_);
    if (res != VK_SUCCESS) {
        log::error("vkCreateInstance failed (%d)", static_cast<int>(res));
        return false;
    }

    if (validation_enabled_) {
        auto create_dbg = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance_, "vkCreateDebugUtilsMessengerEXT"));
        if (create_dbg) {
            create_dbg(instance_, &dbg_ci, nullptr, &debug_messenger_);
        }
    }
    return true;
}

bool VulkanBackend::create_surface_and_device(HWND hwnd, HINSTANCE hinstance) {
    if (hwnd != nullptr) {
        VkWin32SurfaceCreateInfoKHR sci{};
        sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        sci.hinstance = hinstance;
        sci.hwnd = hwnd;
        if (vkCreateWin32SurfaceKHR(instance_, &sci, nullptr, &surface_) != VK_SUCCESS) {
            log::error("vkCreateWin32SurfaceKHR failed");
            return false;
        }
    }

    uint32_t dev_cnt = 0;
    vkEnumeratePhysicalDevices(instance_, &dev_cnt, nullptr);
    if (dev_cnt == 0) {
        log::error("No Vulkan physical devices found");
        return false;
    }
    std::vector<VkPhysicalDevice> devs(dev_cnt);
    vkEnumeratePhysicalDevices(instance_, &dev_cnt, devs.data());

    int best_score = -1;
    uint32_t best_family = 0;
    VkPhysicalDevice best_dev = VK_NULL_HANDLE;

    for (VkPhysicalDevice pd : devs) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) {
            continue;
        }

        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcnt, nullptr);
        std::vector<VkQueueFamilyProperties> qprops(qcnt);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcnt, qprops.data());

        uint32_t chosen_fam = UINT32_MAX;
        for (uint32_t q = 0; q < qcnt; ++q) {
            if ((qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0) continue;
            if (surface_ != VK_NULL_HANDLE) {
                VkBool32 sup = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(pd, q, surface_, &sup);
                if (!sup) continue;
            }
            chosen_fam = q;
            break;
        }
        if (chosen_fam == UINT32_MAX) continue;

        int score = 10;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 100;

        if (score > best_score) {
            best_score = score;
            best_dev = pd;
            best_family = chosen_fam;
        }
    }

    if (best_dev == VK_NULL_HANDLE) {
        log::error("No suitable Vulkan 1.3 GPU found");
        return false;
    }

    physical_device_ = best_dev;
    graphics_family_ = best_family;

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(physical_device_, &props);
    max_sampler_anisotropy_ = props.limits.maxSamplerAnisotropy;
    log::info("Vulkan 1.3 GPU: %s (validation=%s, vsync=%s, fxaa=%s, af=%ux)",
              props.deviceName, validation_enabled_ ? "on" : "off",
              opts_.vsync ? "on" : "off",
              opts_.fxaa ? "on" : "off",
              opts_.anisotropic_filtering);

    // Pick supported depth/stencil format (preferring formats supporting sampling + transfer for depth resolve)
    const VkFormatFeatureFlags desired_ds_feats =
        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
        VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
        VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    VkFormat chosen_depth = VK_FORMAT_UNDEFINED;
    bool chosen_linear = false;
    for (VkFormat cand : {VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT}) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(physical_device_, cand, &fp);
        if ((fp.optimalTilingFeatures & desired_ds_feats) == desired_ds_feats) {
            chosen_depth = cand;
            chosen_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
            break;
        }
        if (chosen_depth == VK_FORMAT_UNDEFINED &&
            (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
            chosen_depth = cand;
            chosen_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
        }
    }
    if (chosen_depth != VK_FORMAT_UNDEFINED) {
        depth_format_ = chosen_depth;
        depth_linear_filter_supported_ = chosen_linear;
    }

    // Query supported features so we only enable what's actually supported
    VkPhysicalDeviceVulkan13Features sup13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features sup12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    sup12.pNext = &sup13;
    VkPhysicalDeviceFeatures2 sup2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    sup2.pNext = &sup12;
    vkGetPhysicalDeviceFeatures2(physical_device_, &sup2);

    VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    en13.dynamicRendering = VK_TRUE;
    en13.synchronization2 = VK_TRUE;
    en13.shaderDemoteToHelperInvocation = sup13.shaderDemoteToHelperInvocation;

    VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    en12.pNext = &en13;
    en12.bufferDeviceAddress = sup12.bufferDeviceAddress;
    en12.descriptorIndexing = sup12.descriptorIndexing;
    en12.runtimeDescriptorArray = sup12.runtimeDescriptorArray;
    en12.descriptorBindingPartiallyBound = sup12.descriptorBindingPartiallyBound;
    en12.descriptorBindingSampledImageUpdateAfterBind = sup12.descriptorBindingSampledImageUpdateAfterBind;
    en12.descriptorBindingStorageBufferUpdateAfterBind = sup12.descriptorBindingStorageBufferUpdateAfterBind;
    en12.shaderSampledImageArrayNonUniformIndexing = sup12.shaderSampledImageArrayNonUniformIndexing;
    en12.shaderStorageBufferArrayNonUniformIndexing = sup12.shaderStorageBufferArrayNonUniformIndexing;
    en12.scalarBlockLayout = sup12.scalarBlockLayout;

    VkPhysicalDeviceFeatures2 en2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    en2.pNext = &en12;
    en2.features.textureCompressionBC = sup2.features.textureCompressionBC;
    en2.features.independentBlend = sup2.features.independentBlend;
    en2.features.samplerAnisotropy = sup2.features.samplerAnisotropy;
    en2.features.shaderInt64 = sup2.features.shaderInt64;
    en2.features.vertexPipelineStoresAndAtomics = sup2.features.vertexPipelineStoresAndAtomics;
    en2.features.fragmentStoresAndAtomics = sup2.features.fragmentStoresAndAtomics;
    sampler_anisotropy_supported_ = (sup2.features.samplerAnisotropy == VK_TRUE);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = graphics_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    std::vector<const char*> dev_exts;
    if (surface_ != VK_NULL_HANDLE) {
        dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &en2;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.data();

    if (vkCreateDevice(physical_device_, &dci, nullptr, &device_) != VK_SUCCESS) {
        log::error("vkCreateDevice failed");
        return false;
    }

    vkGetDeviceQueue(device_, graphics_family_, 0, &graphics_queue_);
    return true;
}

bool VulkanBackend::create_swapchain(uint32_t width, uint32_t height) {
    if (surface_ == VK_NULL_HANDLE || width == 0 || height == 0) {
        return true;
    }

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps);
    if (caps.currentExtent.width == 0 || caps.currentExtent.height == 0) {
        swapchain_extent_ = {0, 0};
        return true;
    }

    VkExtent2D extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        extent.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    }

    uint32_t fmt_cnt = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_cnt, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(fmt_cnt);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_cnt, fmts.data());
    VkSurfaceFormatKHR chosen = fmts[0];
    for (const auto& f : fmts) {
        if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
            f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = f;
            break;
        }
    }

    uint32_t img_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) {
        img_count = caps.maxImageCount;
    }

    uint32_t pm_cnt = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_cnt, nullptr);
    std::vector<VkPresentModeKHR> pms(pm_cnt);
    if (pm_cnt > 0) {
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &pm_cnt, pms.data());
    }
    VkPresentModeKHR chosen_pm = VK_PRESENT_MODE_FIFO_KHR;
    if (!opts_.vsync) {
        bool has_immediate = false;
        bool has_mailbox = false;
        for (VkPresentModeKHR m : pms) {
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) has_immediate = true;
            if (m == VK_PRESENT_MODE_MAILBOX_KHR) has_mailbox = true;
        }
        if (has_immediate) {
            chosen_pm = VK_PRESENT_MODE_IMMEDIATE_KHR;
        } else if (has_mailbox) {
            chosen_pm = VK_PRESENT_MODE_MAILBOX_KHR;
        }
    }

    VkSwapchainKHR old_sc = swapchain_;

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = img_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = chosen_pm;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old_sc;

    VkSwapchainKHR new_sc = VK_NULL_HANDLE;
    if (vkCreateSwapchainKHR(device_, &sci, nullptr, &new_sc) != VK_SUCCESS) {
        log::error("vkCreateSwapchainKHR failed");
        return false;
    }

    destroy_swapchain();
    swapchain_ = new_sc;
    swapchain_format_ = chosen.format;
    swapchain_extent_ = extent;

    uint32_t actual_cnt = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &actual_cnt, nullptr);
    swapchain_images_.resize(actual_cnt);
    vkGetSwapchainImagesKHR(device_, swapchain_, &actual_cnt, swapchain_images_.data());
    swapchain_layouts_.assign(actual_cnt, VK_IMAGE_LAYOUT_UNDEFINED);

    // Per-swapchain-image render_finished semaphores to satisfy VUID-vkQueueSubmit-pSignalSemaphores-00067
    render_finished_semaphores_.resize(actual_cnt, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo sem_ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < actual_cnt; ++i) {
        if (vkCreateSemaphore(device_, &sem_ci, nullptr, &render_finished_semaphores_[i]) != VK_SUCCESS) {
            return false;
        }
    }
    return true;
}

void VulkanBackend::destroy_swapchain() {
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    for (VkSemaphore s : render_finished_semaphores_) {
        if (s != VK_NULL_HANDLE) {
            vkDestroySemaphore(device_, s, nullptr);
        }
    }
    render_finished_semaphores_.clear();
    swapchain_images_.clear();
    swapchain_layouts_.clear();
    if (swapchain_ != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
}

void VulkanBackend::handle_resize(uint32_t width, uint32_t height) {
    if (width == 0U || height == 0U) {
        minimized_.store(true, std::memory_order_relaxed);
        return;
    }
    minimized_.store(false, std::memory_order_relaxed);
    pending_w_ = width;
    pending_h_ = height;
    need_resize_ = true;
}

uint32_t VulkanBackend::find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props) const {
    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(physical_device_, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((type_bits & (1U << i)) && ((mp.memoryTypes[i].propertyFlags & props) == props)) {
            return i;
        }
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (type_bits & (1U << i)) {
            return i;
        }
    }
    return 0;
}

bool VulkanBackend::create_buffer(VkDeviceSize size,
                                  VkBufferUsageFlags usage,
                                  VkMemoryPropertyFlags props,
                                  VkBuffer& out_buf,
                                  VkDeviceMemory& out_mem,
                                  VkDeviceAddress* out_bda) {
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device_, &bci, nullptr, &out_buf) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_, out_buf, &req);

    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = find_memory_type(req.memoryTypeBits, props);
    if (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) {
        mai.pNext = &flags;
    }
    if (vkAllocateMemory(device_, &mai, nullptr, &out_mem) != VK_SUCCESS) {
        vkDestroyBuffer(device_, out_buf, nullptr);
        out_buf = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(device_, out_buf, out_mem, 0);
    if (out_bda) {
        VkBufferDeviceAddressInfo bdai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        bdai.buffer = out_buf;
        *out_bda = vkGetBufferDeviceAddress(device_, &bdai);
    }
    return true;
}

bool VulkanBackend::create_image(uint32_t width,
                                 uint32_t height,
                                 uint32_t depth,
                                 uint32_t array_layers,
                                 VkImageType type,
                                 VkFormat format,
                                 VkImageUsageFlags usage,
                                 VkImageCreateFlags flags,
                                 VkImage& out_image,
                                 VkDeviceMemory& out_mem) {
    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.flags = flags;
    ici.imageType = type;
    ici.format = format;
    ici.extent = {std::max(1U, width), std::max(1U, height), std::max(1U, depth)};
    ici.mipLevels = 1;
    ici.arrayLayers = std::max(1U, array_layers);
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vkCreateImage(device_, &ici, nullptr, &out_image) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, out_image, &req);

    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = find_memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(device_, &mai, nullptr, &out_mem) != VK_SUCCESS) {
        vkDestroyImage(device_, out_image, nullptr);
        out_image = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(device_, out_image, out_mem, 0);
    return true;
}

void VulkanBackend::transition_image(VkCommandBuffer cmd,
                                     VkImage image,
                                     VkImageLayout& current_layout,
                                     VkImageLayout new_layout,
                                     VkImageAspectFlags aspect,
                                     uint32_t layer_count) {
    if (current_layout == new_layout || image == VK_NULL_HANDLE) {
        return;
    }
    VkImageMemoryBarrier2 bar{};
    bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    bar.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    bar.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    bar.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    bar.dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    bar.oldLayout = current_layout;
    bar.newLayout = new_layout;
    bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.image = image;
    bar.subresourceRange = {aspect, 0, 1, 0, layer_count};

    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &bar;
    vkCmdPipelineBarrier2(cmd, &dep);
    current_layout = new_layout;
}

bool VulkanBackend::create_descriptors_and_defaults() {
    const VkDescriptorPoolSize pool_sizes[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256 + 16384 + 128 + 128},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 64},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 257},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    dpci.maxSets = 7;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = pool_sizes;
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &descriptor_pool_) != VK_SUCCESS) {
        return false;
    }

    struct SetSpec {
        VkDescriptorType type;
        uint32_t count;
        VkDescriptorBindingFlags flags;
    };
    const SetSpec specs[7] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256,
         VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16384,
         VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 128,
         VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 128,
         VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT},
        // SAMPLER heap: PARTIALLY_BOUND only (UPDATE_AFTER_BIND is forbidden on SAMPLER by VUID-03005)
        {VK_DESCRIPTOR_TYPE_SAMPLER, 64, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 256,
         VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT},
    };

    for (int i = 0; i < 7; ++i) {
        VkDescriptorSetLayoutBinding b{};
        b.binding = 0;
        b.descriptorType = specs[i].type;
        b.descriptorCount = specs[i].count;
        b.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

        VkDescriptorSetLayoutBindingFlagsCreateInfo bfci{
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        bfci.bindingCount = 1;
        bfci.pBindingFlags = &specs[i].flags;

        VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        slci.pNext = &bfci;
        if (specs[i].flags & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) {
            slci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        }
        slci.bindingCount = 1;
        slci.pBindings = &b;
        if (vkCreateDescriptorSetLayout(device_, &slci, nullptr, &set_layouts_[i]) != VK_SUCCESS) {
            return false;
        }
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descriptor_pool_;
    dsai.descriptorSetCount = 7;
    dsai.pSetLayouts = set_layouts_;
    if (vkAllocateDescriptorSets(device_, &dsai, descriptor_sets_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(PushConstantsData);

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 7;
    plci.pSetLayouts = set_layouts_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &pipeline_layout_) != VK_SUCCESS) {
        return false;
    }

    // Create 64 samplers for set 4
    std::vector<VkDescriptorImageInfo> samp_infos(64);
    for (uint32_t i = 0; i < 64; ++i) {
        const uint32_t cx = (i >> 4U) & 0x3U;
        const uint32_t cy = (i >> 2U) & 0x3U;
        const uint32_t flt = i & 0x3U;
        VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sci.magFilter = (flt & 1U) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = (flt & 2U) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = (flt & 2U) ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = map_clamp_mode(cx);
        sci.addressModeV = map_clamp_mode(cy);
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        sci.maxLod = VK_LOD_CLAMP_NONE;
        if (flt == 3U && opts_.anisotropic_filtering >= 2U && sampler_anisotropy_supported_) {
            sci.anisotropyEnable = VK_TRUE;
            sci.maxAnisotropy = std::min(static_cast<float>(opts_.anisotropic_filtering),
                                         max_sampler_anisotropy_);
        }
        if (vkCreateSampler(device_, &sci, nullptr, &samplers_[i]) != VK_SUCCESS) {
            return false;
        }
        samp_infos[i] = {samplers_[i], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    }

    VkWriteDescriptorSet samp_wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    samp_wr.dstSet = descriptor_sets_[4];
    samp_wr.dstBinding = 0;
    samp_wr.dstArrayElement = 0;
    samp_wr.descriptorCount = 64;
    samp_wr.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    samp_wr.pImageInfo = samp_infos.data();
    vkUpdateDescriptorSets(device_, 1, &samp_wr, 0, nullptr);

    // Dummy 64-byte SSBO bound to set 5 [0..31] and set 6 [0]
    if (!create_buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       dummy_ssbo_, dummy_ssbo_mem_)) {
        return false;
    }
    void* p = nullptr;
    vkMapMemory(device_, dummy_ssbo_mem_, 0, 64, 0, &p);
    std::memset(p, 0, 64);
    vkUnmapMemory(device_, dummy_ssbo_mem_);

    VkDescriptorBufferInfo dbuf{dummy_ssbo_, 0, 64};
    std::vector<VkWriteDescriptorSet> ssbo_writes;
    for (uint32_t s = 0; s < 32; ++s) {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = descriptor_sets_[5];
        w.dstBinding = 0;
        w.dstArrayElement = s;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &dbuf;
        ssbo_writes.push_back(w);
    }
    {
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstSet = descriptor_sets_[6];
        w.dstBinding = 0;
        w.dstArrayElement = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w.pBufferInfo = &dbuf;
        ssbo_writes.push_back(w);
    }
    vkUpdateDescriptorSets(device_, static_cast<uint32_t>(ssbo_writes.size()), ssbo_writes.data(), 0, nullptr);

    // Dummy 1x1 white textures (1D, 2D, 3D, Cube) initialized cleanly via one-shot command buffer
    VkBuffer stg_buf = VK_NULL_HANDLE;
    VkDeviceMemory stg_mem = VK_NULL_HANDLE;
    if (!create_buffer(256, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       stg_buf, stg_mem)) {
        return false;
    }
    void* sp = nullptr;
    vkMapMemory(device_, stg_mem, 0, 256, 0, &sp);
    std::memset(sp, 0xFF, 256);
    vkUnmapMemory(device_, stg_mem);

    VkCommandPool init_pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = graphics_family_;
    vkCreateCommandPool(device_, &cpci, nullptr, &init_pool);

    VkCommandBuffer init_cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = init_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    vkAllocateCommandBuffers(device_, &cbai, &init_cmd);

    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(init_cmd, &cbbi);

    const VkImageType itypes[4] = {VK_IMAGE_TYPE_1D, VK_IMAGE_TYPE_2D, VK_IMAGE_TYPE_3D, VK_IMAGE_TYPE_2D};
    const VkImageViewType vtypes[4] = {
        VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_3D, VK_IMAGE_VIEW_TYPE_CUBE};
    const uint32_t layers[4] = {1, 1, 1, 6};
    const VkImageCreateFlags iflags[4] = {0, 0, 0, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT};

    for (int i = 0; i < 4; ++i) {
        if (!create_image(1, 1, 1, layers[i], itypes[i], VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                          iflags[i], dummy_textures_[i].image, dummy_textures_[i].mem)) {
            return false;
        }
        VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        ivci.image = dummy_textures_[i].image;
        ivci.viewType = vtypes[i];
        ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers[i]};
        vkCreateImageView(device_, &ivci, nullptr, &dummy_textures_[i].view);

        VkImageLayout l = VK_IMAGE_LAYOUT_UNDEFINED;
        transition_image(init_cmd, dummy_textures_[i].image, l,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, layers[i]);
        VkBufferImageCopy reg{};
        reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers[i]};
        reg.imageExtent = {1, 1, 1};
        vkCmdCopyBufferToImage(init_cmd, stg_buf, dummy_textures_[i].image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
        transition_image(init_cmd, dummy_textures_[i].image, l,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT, layers[i]);

        update_sampled_image_descriptor(static_cast<uint32_t>(i), 0, dummy_textures_[i].view);
    }

    vkEndCommandBuffer(init_cmd);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &init_cmd;
    vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(graphics_queue_);

    vkDestroyCommandPool(device_, init_pool, nullptr);
    vkDestroyBuffer(device_, stg_buf, nullptr);
    vkFreeMemory(device_, stg_mem, nullptr);
    return true;
}

bool VulkanBackend::create_fxaa_resources() {
    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(device_, &sci, nullptr, &fxaa_sampler_) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo slci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    slci.bindingCount = 1;
    slci.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(device_, &slci, nullptr, &fxaa_desc_layout_) != VK_SUCCESS) {
        return false;
    }

    VkDescriptorPoolSize psz{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kFramesInFlight};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = kFramesInFlight;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &psz;
    if (vkCreateDescriptorPool(device_, &dpci, nullptr, &fxaa_desc_pool_) != VK_SUCCESS) {
        return false;
    }

    std::array<VkDescriptorSetLayout, kFramesInFlight> layouts{};
    layouts.fill(fxaa_desc_layout_);
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = fxaa_desc_pool_;
    dsai.descriptorSetCount = kFramesInFlight;
    dsai.pSetLayouts = layouts.data();
    if (vkAllocateDescriptorSets(device_, &dsai, fxaa_desc_sets_) != VK_SUCCESS) {
        return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(float) * 2U;

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &fxaa_desc_layout_;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(device_, &plci, nullptr, &fxaa_pipe_layout_) != VK_SUCCESS) {
        return false;
    }

    VkShaderModuleCreateInfo vsm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vsm.codeSize = sizeof(kFxaaVertSpirv);
    vsm.pCode = kFxaaVertSpirv;
    VkShaderModule vert_mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device_, &vsm, nullptr, &vert_mod) != VK_SUCCESS) {
        return false;
    }

    VkShaderModuleCreateInfo fsm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fsm.codeSize = sizeof(kFxaaFragSpirv);
    fsm.pCode = kFxaaFragSpirv;
    VkShaderModule frag_mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device_, &fsm, nullptr, &frag_mod) != VK_SUCCESS) {
        vkDestroyShaderModule(device_, vert_mod, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag_mod;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};

    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    const VkFormat color_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rend.colorAttachmentCount = 1;
    rend.pColorAttachmentFormats = &color_fmt;

    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.pNext = &rend;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = fxaa_pipe_layout_;

    const VkResult res = vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &fxaa_pipeline_);
    vkDestroyShaderModule(device_, frag_mod, nullptr);
    vkDestroyShaderModule(device_, vert_mod, nullptr);
    return res == VK_SUCCESS;
}

void VulkanBackend::destroy_fxaa_resources() {
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    if (fxaa_view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(device_, fxaa_view_, nullptr);
        fxaa_view_ = VK_NULL_HANDLE;
    }
    if (fxaa_image_ != VK_NULL_HANDLE) {
        vkDestroyImage(device_, fxaa_image_, nullptr);
        fxaa_image_ = VK_NULL_HANDLE;
    }
    if (fxaa_memory_ != VK_NULL_HANDLE) {
        vkFreeMemory(device_, fxaa_memory_, nullptr);
        fxaa_memory_ = VK_NULL_HANDLE;
    }
    fxaa_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    fxaa_w_ = 0;
    fxaa_h_ = 0;

    if (fxaa_pipeline_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(device_, fxaa_pipeline_, nullptr);
        fxaa_pipeline_ = VK_NULL_HANDLE;
    }
    if (fxaa_pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(device_, fxaa_pipe_layout_, nullptr);
        fxaa_pipe_layout_ = VK_NULL_HANDLE;
    }
    if (fxaa_desc_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(device_, fxaa_desc_pool_, nullptr);
        fxaa_desc_pool_ = VK_NULL_HANDLE;
    }
    for (auto& ds : fxaa_desc_sets_) {
        ds = VK_NULL_HANDLE;
    }
    if (fxaa_desc_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(device_, fxaa_desc_layout_, nullptr);
        fxaa_desc_layout_ = VK_NULL_HANDLE;
    }
    if (fxaa_sampler_ != VK_NULL_HANDLE) {
        vkDestroySampler(device_, fxaa_sampler_, nullptr);
        fxaa_sampler_ = VK_NULL_HANDLE;
    }
}

bool VulkanBackend::ensure_fxaa_target(uint32_t width, uint32_t height) {
    if (width == 0U || height == 0U) {
        return false;
    }
    if (fxaa_image_ != VK_NULL_HANDLE && fxaa_w_ == width && fxaa_h_ == height) {
        return true;
    }
    if (fxaa_image_ != VK_NULL_HANDLE) {
        vkQueueWaitIdle(graphics_queue_);
        if (fxaa_view_ != VK_NULL_HANDLE) {
            vkDestroyImageView(device_, fxaa_view_, nullptr);
            fxaa_view_ = VK_NULL_HANDLE;
        }
        vkDestroyImage(device_, fxaa_image_, nullptr);
        fxaa_image_ = VK_NULL_HANDLE;
        if (fxaa_memory_ != VK_NULL_HANDLE) {
            vkFreeMemory(device_, fxaa_memory_, nullptr);
            fxaa_memory_ = VK_NULL_HANDLE;
        }
        fxaa_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
        fxaa_w_ = 0;
        fxaa_h_ = 0;
    }

    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!create_image(width, height, 1, 1, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, usage, 0,
                      fxaa_image_, fxaa_memory_)) {
        return false;
    }
    VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vci.image = fxaa_image_;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_R8G8B8A8_UNORM;
    vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(device_, &vci, nullptr, &fxaa_view_) != VK_SUCCESS) {
        vkDestroyImage(device_, fxaa_image_, nullptr);
        fxaa_image_ = VK_NULL_HANDLE;
        vkFreeMemory(device_, fxaa_memory_, nullptr);
        fxaa_memory_ = VK_NULL_HANDLE;
        return false;
    }
    fxaa_w_ = width;
    fxaa_h_ = height;
    fxaa_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

bool VulkanBackend::create_frame_resources() {
    for (uint32_t i = 0; i < kFramesInFlight; ++i) {
        auto& f = frames_[i];
        VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = graphics_family_;
        if (vkCreateCommandPool(device_, &cpci, nullptr, &f.cmd_pool) != VK_SUCCESS) {
            return false;
        }
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        cbai.commandPool = f.cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device_, &cbai, &f.cmd) != VK_SUCCESS) {
            return false;
        }
        VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        if (vkCreateSemaphore(device_, &sci, nullptr, &f.image_available) != VK_SUCCESS) {
            return false;
        }
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        if (vkCreateFence(device_, &fci, nullptr, &f.in_flight) != VK_SUCCESS) {
            return false;
        }
        if (!create_buffer(
                kUploadRingSize,
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                f.upload_buf, f.upload_mem, &f.upload_bda)) {
            return false;
        }
        void* p = nullptr;
        vkMapMemory(device_, f.upload_mem, 0, kUploadRingSize, 0, &p);
        f.upload_mapped = static_cast<uint8_t*>(p);
        f.upload_cursor = 0;
    }
    return true;
}

bool VulkanBackend::begin_frame() {
    if (!initialized_) {
        return false;
    }
    if (frame_active_) {
        return true;
    }
    ScopedPerfNs begin_timer(PerfStats::instance().vk_begin_ns);

    auto& f = frames_[frame_slot_];
    vkWaitForFences(device_, 1, &f.in_flight, VK_TRUE, UINT64_MAX);
    vkResetFences(device_, 1, &f.in_flight);
    texture_cache_.on_begin_frame();

    for (auto& db : f.deferred_buffers) {
        if (db.buf != VK_NULL_HANDLE) vkDestroyBuffer(device_, db.buf, nullptr);
        if (db.mem != VK_NULL_HANDLE) vkFreeMemory(device_, db.mem, nullptr);
    }
    f.deferred_buffers.clear();
    f.upload_cursor = 0;

    if (need_resize_ && pending_w_ > 0 && pending_h_ > 0) {
        need_resize_ = false;
        vkDeviceWaitIdle(device_);
        create_swapchain(pending_w_, pending_h_);
    }

    vkResetCommandBuffer(f.cmd, 0);
    VkCommandBufferBeginInfo cbbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(f.cmd, &cbbi) != VK_SUCCESS) {
        return false;
    }

    frame_active_ = true;
    in_rendering_ = false;
    active_color_ = nullptr;
    active_depth_ = nullptr;
    return true;
}

bool VulkanBackend::alloc_upload(size_t size, size_t alignment, RingAllocation& out_alloc) {
    if (!frame_active_ && !begin_frame()) {
        return false;
    }
    auto& f = frames_[frame_slot_];
    const size_t align = std::max<size_t>(alignment, 16U);
    const VkDeviceSize aligned_off = (f.upload_cursor + align - 1U) & ~static_cast<VkDeviceSize>(align - 1U);
    if (aligned_off + size <= kUploadRingSize) {
        out_alloc.cpu_ptr = f.upload_mapped + aligned_off;
        out_alloc.buffer = f.upload_buf;
        out_alloc.offset = aligned_off;
        out_alloc.device_address = f.upload_bda + aligned_off;
        f.upload_cursor = aligned_off + size;
        return true;
    }

    // Overflow fallback for exceptionally large frame allocations
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkDeviceAddress bda = 0;
    if (!create_buffer(size,
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                           VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                           VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       buf, mem, &bda)) {
        return false;
    }
    void* ptr = nullptr;
    vkMapMemory(device_, mem, 0, size, 0, &ptr);
    f.deferred_buffers.push_back({buf, mem});
    out_alloc.cpu_ptr = ptr;
    out_alloc.buffer = buf;
    out_alloc.offset = 0;
    out_alloc.device_address = bda;
    return true;
}

void VulkanBackend::defer_buffer_free(VkBuffer buf, VkDeviceMemory mem) {
    frames_[frame_slot_].deferred_buffers.push_back({buf, mem});
}

EdramAttachment* VulkanBackend::ensure_color_target(uint32_t edram_tiles,
                                                      uint32_t width,
                                                      uint32_t height,
                                                      float scale) {
    // Align backing eDRAM targets to Xenos eDRAM tile width (80 px) and Resolve tile height (32 px)
    // in guest pixels BEFORE scaling, so non-aligned offscreen draws (e.g. 250x200 / 373x410 APB props)
    // and their aligned Resolves (256x224 / 320x200 / 384x416) always reference the same backing image
    // even at 1.5x / 2x / 3x internal scale.
    const uint32_t gw = ((std::max(1U, width) + 79U) / 80U) * 80U;
    const uint32_t gh = (std::max(1U, height) + 31U) & ~31U;
    const float s = (std::isfinite(scale) && scale > 1.0f) ? scale : 1.0f;
    const uint32_t w = std::min(4096U, std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(gw) * static_cast<double>(s)))));
    const uint32_t h = std::min(2304U, std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(gh) * static_cast<double>(s)))));
    const uint64_t key = make_edram_key(edram_tiles, w, h);
    auto it = edram_colors_.find(key);
    if (it != edram_colors_.end()) {
        last_color_target_ = &it->second;
        return &it->second;
    }

    EdramAttachment att{};
    att.key = key;
    att.edram_tiles = edram_tiles;
    att.width = w;
    att.height = h;
    att.guest_width = gw;
    att.guest_height = gh;
    att.scale = s;
    att.is_depth = false;
    att.format = VK_FORMAT_R8G8B8A8_UNORM;

    if (!create_image(w, h, 1, 1, VK_IMAGE_TYPE_2D, att.format,
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      0, att.image, att.memory)) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = att.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = att.format;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCreateImageView(device_, &ivci, nullptr, &att.view);

    // Clear initial eDRAM image cleanly once
    if (frame_active_) {
        end_rendering_if_active();
        transition_image(current_cmd(), att.image, att.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue cv{};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(current_cmd(), att.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
    }

    auto [ins, ok] = edram_colors_.emplace(key, att);
    last_color_target_ = &ins->second;
    return &ins->second;
}

EdramAttachment* VulkanBackend::ensure_depth_target(uint32_t edram_tiles,
                                                      uint32_t width,
                                                      uint32_t height,
                                                      float scale) {
    const uint32_t gw = ((std::max(1U, width) + 79U) / 80U) * 80U;
    const uint32_t gh = (std::max(1U, height) + 31U) & ~31U;
    const float s = (std::isfinite(scale) && scale > 1.0f) ? scale : 1.0f;
    const uint32_t w = std::min(4096U, std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(gw) * static_cast<double>(s)))));
    const uint32_t h = std::min(2304U, std::max(1U, static_cast<uint32_t>(std::lround(static_cast<double>(gh) * static_cast<double>(s)))));
    const uint64_t key = make_edram_key(edram_tiles, w, h) ^ 0x8000000000000000ULL;
    auto it = edram_depths_.find(key);
    if (it != edram_depths_.end()) {
        return &it->second;
    }

    EdramAttachment att{};
    att.key = key;
    att.edram_tiles = edram_tiles;
    att.width = w;
    att.height = h;
    att.guest_width = gw;
    att.guest_height = gh;
    att.scale = s;
    att.is_depth = true;
    att.format = depth_format_;

    if (!create_image(w, h, 1, 1, VK_IMAGE_TYPE_2D, att.format,
                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                      0, att.image, att.memory)) {
        return nullptr;
    }
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = att.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = att.format;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
    vkCreateImageView(device_, &ivci, nullptr, &att.view);

    if (frame_active_) {
        end_rendering_if_active();
        transition_image(current_cmd(), att.image, att.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        VkClearDepthStencilValue dv{1.0f, 0};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(current_cmd(), att.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rng);
    }

    auto [ins, ok] = edram_depths_.emplace(key, att);
    return &ins->second;
}

void VulkanBackend::begin_rendering_if_needed(EdramAttachment* color,
                                              EdramAttachment* depth,
                                              uint32_t width,
                                              uint32_t height,
                                              uint32_t color_count,
                                              EdramAttachment* color1) {
    if (!frame_active_ && !begin_frame()) {
        return;
    }
    const uint32_t max_w = color ? color->width : (depth ? depth->width : 1280U);
    const uint32_t max_h = color ? color->height : (depth ? depth->height : 720U);
    const uint32_t w = std::max(1U, std::min(width, max_w));
    const uint32_t h = std::max(1U, std::min(height, max_h));

    uint32_t effective_colors = color_count;
    if (effective_colors > 0U && !color) {
        effective_colors = 0U;
    }
    if (effective_colors > 2U) {
        effective_colors = 2U;
    }
    EdramAttachment* resolved_c1 = color1;
    if (effective_colors == 2U && !resolved_c1) {
        resolved_c1 = ensure_color_target(color->edram_tiles + 64U,
                                          color->guest_width ? color->guest_width : max_w,
                                          color->guest_height ? color->guest_height : max_h,
                                          color->scale);
        if (!resolved_c1) {
            effective_colors = 1U;
        }
    }

    if (in_rendering_ && active_color_ == color && active_color1_ == resolved_c1 &&
        active_color_count_ == effective_colors && active_depth_ == depth &&
        active_rt_w_ == w && active_rt_h_ == h) {
        return;
    }
    end_rendering_if_active();

    VkCommandBuffer cmd = current_cmd();
    if (effective_colors >= 1U && color) {
        transition_image(cmd, color->image, color->layout,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (effective_colors >= 2U && resolved_c1) {
        transition_image(cmd, resolved_c1->image, resolved_c1->layout,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (depth) {
        transition_image(cmd, depth->image, depth->layout,
                         VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
    }

    VkRenderingAttachmentInfo ca[2]{};
    if (effective_colors >= 1U && color) {
        ca[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[0].imageView = color->view;
        ca[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (effective_colors >= 2U && resolved_c1) {
        ca[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[1].imageView = resolved_c1->view;
        ca[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingAttachmentInfo da{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (depth) {
        da.imageView = depth->view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {w, h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = effective_colors;
    ri.pColorAttachments = effective_colors > 0U ? ca : nullptr;
    ri.pDepthAttachment = depth ? &da : nullptr;
    ri.pStencilAttachment = depth ? &da : nullptr;

    vkCmdBeginRendering(cmd, &ri);
    in_rendering_ = true;
    active_color_ = color;
    active_color1_ = resolved_c1;
    active_color_count_ = effective_colors;
    active_depth_ = depth;
    active_rt_w_ = w;
    active_rt_h_ = h;
}

void VulkanBackend::end_rendering_if_active() {
    if (!in_rendering_ || !frame_active_) {
        return;
    }
    vkCmdEndRendering(current_cmd());
    in_rendering_ = false;
}

void VulkanBackend::clear_targets(EdramAttachment* color,
                                  EdramAttachment* depth,
                                  bool clear_color,
                                  const float clear_rgba[4],
                                  bool clear_depth,
                                  float clear_depth_val,
                                  uint32_t clear_stencil_val,
                                  const VkRect2D& rect) {
    if (!frame_active_ && !begin_frame()) {
        return;
    }
    VkCommandBuffer cmd = current_cmd();

    const bool full_c = color && rect.offset.x == 0 && rect.offset.y == 0 &&
                        rect.extent.width >= color->width && rect.extent.height >= color->height;
    const bool full_d = depth && rect.offset.x == 0 && rect.offset.y == 0 &&
                        rect.extent.width >= depth->width && rect.extent.height >= depth->height;

    if ((clear_color && !full_c) || (clear_depth && !full_d)) {
        const uint32_t rw = color ? color->width : (depth ? depth->width : 1280U);
        const uint32_t rh = color ? color->height : (depth ? depth->height : 720U);
        begin_rendering_if_needed(color, depth, rw, rh);
        VkClearAttachment atts[2]{};
        uint32_t att_cnt = 0;
        if (clear_color && color) {
            atts[att_cnt].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            atts[att_cnt].colorAttachment = 0;
            std::memcpy(atts[att_cnt].clearValue.color.float32, clear_rgba, 16);
            ++att_cnt;
        }
        if (clear_depth && depth) {
            atts[att_cnt].aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
            atts[att_cnt].clearValue.depthStencil = {clear_depth_val, clear_stencil_val};
            ++att_cnt;
        }
        VkClearRect crect{rect, 0, 1};
        crect.rect.extent.width = std::min(crect.rect.extent.width, rw - std::min(static_cast<uint32_t>(crect.rect.offset.x), rw));
        crect.rect.extent.height = std::min(crect.rect.extent.height, rh - std::min(static_cast<uint32_t>(crect.rect.offset.y), rh));
        if (att_cnt > 0 && crect.rect.extent.width > 0 && crect.rect.extent.height > 0) {
            vkCmdClearAttachments(cmd, att_cnt, atts, 1, &crect);
        }
        return;
    }

    end_rendering_if_active();
    if (clear_color && color) {
        transition_image(cmd, color->image, color->layout,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        VkClearColorValue cv{};
        std::memcpy(cv.float32, clear_rgba, 16);
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd, color->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &rng);
    }
    if (clear_depth && depth) {
        transition_image(cmd, depth->image, depth->layout,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT);
        VkClearDepthStencilValue dv{clear_depth_val, clear_stencil_val};
        VkImageSubresourceRange rng{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(cmd, depth->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &rng);
    }
}

void VulkanBackend::resolve_edram_to_texture(EdramAttachment* src,
                                             uint32_t dst_phys,
                                             uint32_t dst_full_width,
                                             uint32_t dst_full_height,
                                             uint32_t src_w,
                                             uint32_t src_h,
                                             uint32_t dst_x,
                                             uint32_t dst_y,
                                             uint32_t xenos_format,
                                             uint32_t dst_swizzle,
                                             uint32_t guest_full_width,
                                             uint32_t guest_full_height) {
    if (!src || dst_phys == 0 || !frame_active_) {
        return;
    }
    ScopedPerfNs resolve_timer(PerfStats::instance().vk_resolve_ns);
    end_rendering_if_active();
    VkCommandBuffer cmd = current_cmd();

    CachedTexture* dst = texture_cache_.acquire_resolved_rt(
        dst_phys, dst_full_width, dst_full_height, VK_FORMAT_R8G8B8A8_UNORM, xenos_format,
        dst_swizzle, cmd, false, guest_full_width, guest_full_height);
    if (!dst) {
        return;
    }

    const uint32_t copy_w = std::min({src->width, src_w, (dst_x < dst->width) ? (dst->width - dst_x) : 0U});
    const uint32_t copy_h = std::min({src->height, src_h, (dst_y < dst->height) ? (dst->height - dst_y) : 0U});
    if (copy_w == 0U || copy_h == 0U) {
        return;
    }

    transition_image(cmd, src->image, src->layout,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    transition_image(cmd, dst->image, dst->layout,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffset = {0, 0, 0};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffset = {static_cast<int32_t>(dst_x), static_cast<int32_t>(dst_y), 0};
    region.extent = {copy_w, copy_h, 1};
    vkCmdCopyImage(cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    transition_image(cmd, dst->image, dst->layout,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    dst->resolve_generation = texture_cache_.next_resolve_generation();
}

void VulkanBackend::resolve_edram_depth_to_texture(EdramAttachment* src_depth,
                                                   uint32_t dst_phys,
                                                   uint32_t dst_full_width,
                                                   uint32_t dst_full_height,
                                                   uint32_t src_w,
                                                   uint32_t src_h,
                                                   uint32_t dst_x,
                                                   uint32_t dst_y,
                                                   uint32_t xenos_format,
                                                   uint32_t guest_full_width,
                                                   uint32_t guest_full_height) {
    if (!src_depth || !src_depth->is_depth || dst_phys == 0 || !frame_active_) {
        return;
    }
    ScopedPerfNs resolve_timer(PerfStats::instance().vk_resolve_ns);
    end_rendering_if_active();
    VkCommandBuffer cmd = current_cmd();

    CachedTexture* dst = texture_cache_.acquire_resolved_rt(
        dst_phys, dst_full_width, dst_full_height, depth_format_, xenos_format,
        0x00000B48U, cmd, true, guest_full_width, guest_full_height);
    if (!dst) {
        return;
    }

    const uint32_t copy_w = std::min({src_depth->width, src_w, (dst_x < dst->width) ? (dst->width - dst_x) : 0U});
    const uint32_t copy_h = std::min({src_depth->height, src_h, (dst_y < dst->height) ? (dst->height - dst_y) : 0U});
    if (copy_w == 0U || copy_h == 0U) {
        return;
    }

    const VkImageAspectFlags ds_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    transition_image(cmd, src_depth->image, src_depth->layout,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ds_aspect);
    transition_image(cmd, dst->image, dst->layout,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, ds_aspect);

    VkImageCopy region{};
    region.srcSubresource = {ds_aspect, 0, 0, 1};
    region.srcOffset = {0, 0, 0};
    region.dstSubresource = {ds_aspect, 0, 0, 1};
    region.dstOffset = {static_cast<int32_t>(dst_x), static_cast<int32_t>(dst_y), 0};
    region.extent = {copy_w, copy_h, 1};
    vkCmdCopyImage(cmd, src_depth->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    transition_image(cmd, dst->image, dst->layout,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, ds_aspect);
}

bool VulkanBackend::update_fps_hud_image(VkCommandBuffer cmd) {
    constexpr uint32_t kHudW = 184U;
    constexpr uint32_t kHudH = 32U;

    const auto now = std::chrono::steady_clock::now();
    bool need_upload = !fps_hud_has_pixels_;
    if (!fps_hud_time_init_) {
        fps_hud_time_init_ = true;
        fps_last_sample_time_ = now;
        fps_frames_accum_ = 0U;
        need_upload = true;
    } else {
        ++fps_frames_accum_;
        const double elapsed_ms =
            std::chrono::duration<double, std::milli>(now - fps_last_sample_time_).count();
        if (elapsed_ms >= 250.0 && fps_frames_accum_ > 0U) {
            const double sec = elapsed_ms / 1000.0;
            fps_display_val_ = static_cast<uint32_t>(
                std::clamp<long>(std::lround(static_cast<double>(fps_frames_accum_) / sec), 0L, 9999L));
            fps_ms_val_ = static_cast<float>(elapsed_ms / static_cast<double>(fps_frames_accum_));
            fps_last_sample_time_ = now;
            fps_frames_accum_ = 0U;
            need_upload = true;
        }
    }

    if (fps_hud_image_ == VK_NULL_HANDLE) {
        if (!create_image(kHudW, kHudH, 1, 1, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          0, fps_hud_image_, fps_hud_memory_)) {
            return false;
        }
        fps_hud_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
        need_upload = true;
    }

    if (!need_upload) {
        return true;
    }

    const size_t pixel_bytes = static_cast<size_t>(kHudW) * kHudH * 4U;
    RingAllocation staging{};
    if (!alloc_upload(pixel_bytes, 16U, staging)) {
        return false;
    }
    auto* px = static_cast<uint8_t*>(staging.cpu_ptr);

    auto put_px = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        if (x >= kHudW || y >= kHudH) return;
        const size_t off = (static_cast<size_t>(y) * kHudW + x) * 4U;
        px[off + 0U] = r;
        px[off + 1U] = g;
        px[off + 2U] = b;
        px[off + 3U] = a;
    };

    // Wakfu Sanctuary Slate + Eliatrope Cyan/Gold Border
    for (uint32_t y = 0; y < kHudH; ++y) {
        const uint8_t bg_r = static_cast<uint8_t>(14U - (y * 4U) / kHudH);
        const uint8_t bg_g = static_cast<uint8_t>(30U - (y * 6U) / kHudH);
        const uint8_t bg_b = static_cast<uint8_t>(42U - (y * 8U) / kHudH);
        for (uint32_t x = 0; x < kHudW; ++x) {
            if (x == 0U || y == 0U || x + 1U == kHudW || y + 1U == kHudH) {
                put_px(x, y, 56, 226, 240, 255);  // Luminous Wakfu cyan outer frame
            } else if (x == 1U || y == 1U || x + 2U == kHudW || y + 2U == kHudH) {
                put_px(x, y, 22, 62, 82, 255);    // Carved dark teal bevel
            } else {
                put_px(x, y, bg_r, bg_g, bg_b, 255);
            }
        }
    }
    // Gold corner diamond pips matching Wakfu UI framing
    for (uint32_t dy = 0; dy < 3U; ++dy) {
        for (uint32_t dx = 0; dx < 3U; ++dx) {
            put_px(dx, dy, 223, 180, 90, 255);
            put_px(kHudW - 1U - dx, dy, 223, 180, 90, 255);
            put_px(dx, kHudH - 1U - dy, 223, 180, 90, 255);
            put_px(kHudW - 1U - dx, kHudH - 1U - dy, 223, 180, 90, 255);
        }
    }

    auto glyph_rows = [](char ch, uint8_t rows[7]) {
        static const uint8_t kDigits[10][7] = {
            {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
            {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
            {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F},  // 2
            {0x1F, 0x02, 0x04, 0x06, 0x01, 0x11, 0x0E},  // 3
            {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
            {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
            {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
            {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
            {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
            {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
        };
        if (ch >= '0' && ch <= '9') {
            std::memcpy(rows, kDigits[ch - '0'], 7);
            return;
        }
        switch (ch) {
        case 'F': { static const uint8_t g[7] = {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}; std::memcpy(rows, g, 7); return; }
        case 'P': { static const uint8_t g[7] = {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}; std::memcpy(rows, g, 7); return; }
        case 'S': { static const uint8_t g[7] = {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}; std::memcpy(rows, g, 7); return; }
        case 'M': { static const uint8_t g[7] = {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}; std::memcpy(rows, g, 7); return; }
        case '.': { static const uint8_t g[7] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}; std::memcpy(rows, g, 7); return; }
        case '-': { static const uint8_t g[7] = {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}; std::memcpy(rows, g, 7); return; }
        default:  { std::memset(rows, 0, 7); return; }
        }
    };

    char text[24]{};
    if (fps_display_val_ > 0U) {
        std::snprintf(text, sizeof(text), "%3u FPS %4.1fMS",
                      std::min(fps_display_val_, 999U),
                      std::clamp(fps_ms_val_, 0.0f, 99.9f));
    } else {
        std::snprintf(text, sizeof(text), "--- FPS --.-MS");
    }

    const int text_len = static_cast<int>(std::strlen(text));
    const int x_start = 9;
    const int y_start = 9;
    for (int i = 0; i < text_len; ++i) {
        uint8_t rows[7]{};
        glyph_rows(text[i], rows);
        uint8_t cr = 242, cg = 239, cb = 228;  // Parchment ivory
        if (i >= 4 && i <= 6) {
            cr = 56; cg = 226; cb = 240;      // Wakfu cyan ("FPS")
        } else if (i >= 8) {
            cr = 223; cg = 180; cb = 90;      // Ancient gold (frame ms)
        }
        const int gx = x_start + i * 12;
        for (int r = 0; r < 7; ++r) {
            for (int c = 0; c < 5; ++c) {
                if ((rows[r] & (1U << (4 - c))) == 0U) continue;
                for (int sy = 0; sy < 2; ++sy) {
                    for (int sx = 0; sx < 2; ++sx) {
                        put_px(static_cast<uint32_t>(gx + c * 2 + sx + 1),
                               static_cast<uint32_t>(y_start + r * 2 + sy + 1),
                               6, 12, 18, 255);
                        put_px(static_cast<uint32_t>(gx + c * 2 + sx),
                               static_cast<uint32_t>(y_start + r * 2 + sy),
                               cr, cg, cb, 255);
                    }
                }
            }
        }
    }

    transition_image(cmd, fps_hud_image_, fps_hud_layout_,
                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = staging.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kHudW, kHudH, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, fps_hud_image_,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    transition_image(cmd, fps_hud_image_, fps_hud_layout_,
                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    fps_hud_has_pixels_ = true;
    return true;
}

bool VulkanBackend::present_and_capture(uint32_t front_phys,
                                        bool capture_this_frame,
                                        const std::filesystem::path& capture_path,
                                        bool* out_captured_non_black,
                                        FrameImageStats* out_stats) {
    if (!frame_active_) {
        if (!begin_frame()) {
            return false;
        }
    }
    ScopedPerfNs present_timer(PerfStats::instance().vk_present_ns);
    end_rendering_if_active();

    VkCommandBuffer cmd = current_cmd();
    auto& f = frames_[frame_slot_];

    // Pick best source image: explicit resolved frontbuffer, most recent resolved RT, or live eDRAM Color0
    VkImage src_image = VK_NULL_HANDLE;
    VkImageLayout* src_layout_ptr = nullptr;
    VkImageView src_view = VK_NULL_HANDLE;
    uint32_t src_w = 1280;
    uint32_t src_h = 720;

    CachedTexture* rt = (front_phys != 0) ? texture_cache_.find_resolved_rt_at(front_phys) : nullptr;
    if (!rt) rt = texture_cache_.most_recent_resolved_rt();
    if (rt && rt->image != VK_NULL_HANDLE) {
        src_image = rt->image;
        src_layout_ptr = &rt->layout;
        src_view = rt->view;
        src_w = rt->width;
        src_h = rt->height;
    } else if (last_color_target_ && last_color_target_->image != VK_NULL_HANDLE) {
        src_image = last_color_target_->image;
        src_layout_ptr = &last_color_target_->layout;
        src_view = last_color_target_->view;
        src_w = last_color_target_->width;
        src_h = last_color_target_->height;
    } else {
        EdramAttachment* fallback = ensure_color_target(0, 1280, 720);
        src_image = fallback->image;
        src_layout_ptr = &fallback->layout;
        src_view = fallback->view;
        src_w = fallback->width;
        src_h = fallback->height;
    }

    VkImage present_src_image = src_image;
    VkImageLayout* present_src_layout_ptr = src_layout_ptr;
    if (opts_.fxaa && fxaa_pipeline_ != VK_NULL_HANDLE && src_view != VK_NULL_HANDLE &&
        ensure_fxaa_target(src_w, src_h)) {
        transition_image(cmd, src_image, *src_layout_ptr,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transition_image(cmd, fxaa_image_, fxaa_layout_,
                         VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

        VkDescriptorImageInfo fxaa_di{fxaa_sampler_, src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet fxaa_wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        fxaa_wr.dstSet = fxaa_desc_sets_[frame_slot_];
        fxaa_wr.dstBinding = 0;
        fxaa_wr.dstArrayElement = 0;
        fxaa_wr.descriptorCount = 1;
        fxaa_wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        fxaa_wr.pImageInfo = &fxaa_di;
        vkUpdateDescriptorSets(device_, 1, &fxaa_wr, 0, nullptr);

        VkRenderingAttachmentInfo ca{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        ca.imageView = fxaa_view_;
        ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;

        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {src_w, src_h}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &ca;

        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fxaa_pipeline_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, fxaa_pipe_layout_,
                                0, 1, &fxaa_desc_sets_[frame_slot_], 0, nullptr);
        const float inv_res[2] = {1.0f / static_cast<float>(src_w), 1.0f / static_cast<float>(src_h)};
        vkCmdPushConstants(cmd, fxaa_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(inv_res), inv_res);
        VkViewport fvp{0.0f, 0.0f, static_cast<float>(src_w), static_cast<float>(src_h), 0.0f, 1.0f};
        VkRect2D fsc{{0, 0}, {src_w, src_h}};
        vkCmdSetViewport(cmd, 0, 1, &fvp);
        vkCmdSetScissor(cmd, 0, 1, &fsc);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);

        present_src_image = fxaa_image_;
        present_src_layout_ptr = &fxaa_layout_;
    }

    // Optional persistent readback buffer if capture requested for this frame
    const size_t readback_bytes = static_cast<size_t>(src_w) * src_h * 4U;
    bool used_readback = false;
    if (capture_this_frame && readback_bytes > 0) {
        if (readback_buf_ == VK_NULL_HANDLE || readback_cap_ < readback_bytes) {
            if (readback_mapped_ && readback_mem_ != VK_NULL_HANDLE) {
                vkUnmapMemory(device_, readback_mem_);
                readback_mapped_ = nullptr;
            }
            if (readback_buf_ != VK_NULL_HANDLE) {
                vkDestroyBuffer(device_, readback_buf_, nullptr);
                readback_buf_ = VK_NULL_HANDLE;
            }
            if (readback_mem_ != VK_NULL_HANDLE) {
                vkFreeMemory(device_, readback_mem_, nullptr);
                readback_mem_ = VK_NULL_HANDLE;
            }
            readback_cap_ = 0;
            if (create_buffer(readback_bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              readback_buf_, readback_mem_)) {
                if (vkMapMemory(device_, readback_mem_, 0, readback_bytes, 0, &readback_mapped_) == VK_SUCCESS) {
                    readback_cap_ = readback_bytes;
                }
            }
        }
        if (readback_buf_ != VK_NULL_HANDLE && readback_mapped_ != nullptr) {
            transition_image(cmd, present_src_image, *present_src_layout_ptr,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {src_w, src_h, 1};
            vkCmdCopyImageToBuffer(cmd, present_src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   readback_buf_, 1, &copy);
            used_readback = true;
        }
    }

    const bool fps_hud_ready =
        show_fps_.load(std::memory_order_acquire) ? update_fps_hud_image(cmd) : false;

    bool do_present = (swapchain_ != VK_NULL_HANDLE &&
                       swapchain_extent_.width > 0 && swapchain_extent_.height > 0 &&
                       !minimized_.load(std::memory_order_relaxed));
    uint32_t img_idx = 0;
    if (do_present) {
        VkResult acq = vkAcquireNextImageKHR(device_, swapchain_, UINT64_MAX, f.image_available,
                                             VK_NULL_HANDLE, &img_idx);
        if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
            need_resize_ = true;
            do_present = false;
        } else if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
            do_present = false;
        }
    }

    if (do_present) {
        transition_image(cmd, present_src_image, *present_src_layout_ptr,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
        transition_image(cmd, swapchain_images_[img_idx], swapchain_layouts_[img_idx],
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);

        const VkRect2D dst_rect = opts_.maintain_aspect_16_9
                                      ? compute_aspect_16_9_rect(swapchain_extent_.width, swapchain_extent_.height)
                                      : VkRect2D{{0, 0}, swapchain_extent_};
        if (dst_rect.offset.x > 0 || dst_rect.offset.y > 0 ||
            dst_rect.extent.width < swapchain_extent_.width ||
            dst_rect.extent.height < swapchain_extent_.height) {
            VkClearColorValue black_cv{};
            black_cv.float32[3] = 1.0f;
            VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, swapchain_images_[img_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &black_cv, 1, &rng);
            VkImageMemoryBarrier2 bar{};
            bar.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
            bar.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bar.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
            bar.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bar.image = swapchain_images_[img_idx];
            bar.subresourceRange = rng;
            VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dep.imageMemoryBarrierCount = 1;
            dep.pImageMemoryBarriers = &bar;
            vkCmdPipelineBarrier2(cmd, &dep);
        }

        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(src_w), static_cast<int32_t>(src_h), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[0] = {dst_rect.offset.x, dst_rect.offset.y, 0};
        blit.dstOffsets[1] = {dst_rect.offset.x + static_cast<int32_t>(dst_rect.extent.width),
                              dst_rect.offset.y + static_cast<int32_t>(dst_rect.extent.height), 1};
        vkCmdBlitImage(cmd, present_src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       swapchain_images_[img_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_LINEAR);

        if (fps_hud_ready && fps_hud_image_ != VK_NULL_HANDLE) {
            const int32_t hud_scale =
                std::clamp(static_cast<int32_t>(dst_rect.extent.height) / 600, 1, 3);
            const int32_t draw_w = 184 * hud_scale;
            const int32_t draw_h = 32 * hud_scale;
            const int32_t margin = 12 * hud_scale;
            const int32_t dx1 = std::min<int32_t>(
                static_cast<int32_t>(swapchain_extent_.width),
                dst_rect.offset.x + static_cast<int32_t>(dst_rect.extent.width) - margin);
            const int32_t dy0 = std::max<int32_t>(0, dst_rect.offset.y + margin);
            const int32_t dx0 = dx1 - draw_w;
            const int32_t dy1 = dy0 + draw_h;
            if (dx0 >= 0 && dy1 <= static_cast<int32_t>(swapchain_extent_.height) &&
                dx1 > dx0 && dy1 > dy0) {
                VkImageMemoryBarrier2 hud_bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                hud_bar.srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
                hud_bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                hud_bar.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT;
                hud_bar.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                hud_bar.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                hud_bar.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                hud_bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hud_bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                hud_bar.image = swapchain_images_[img_idx];
                hud_bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                VkDependencyInfo hud_dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                hud_dep.imageMemoryBarrierCount = 1;
                hud_dep.pImageMemoryBarriers = &hud_bar;
                vkCmdPipelineBarrier2(cmd, &hud_dep);

                VkImageBlit hud_blit{};
                hud_blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                hud_blit.srcOffsets[1] = {184, 32, 1};
                hud_blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                hud_blit.dstOffsets[0] = {dx0, dy0, 0};
                hud_blit.dstOffsets[1] = {dx1, dy1, 1};
                vkCmdBlitImage(cmd, fps_hud_image_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               swapchain_images_[img_idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               1, &hud_blit, VK_FILTER_NEAREST);
            }
        }

        transition_image(cmd, swapchain_images_[img_idx], swapchain_layouts_[img_idx],
                         VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_ASPECT_COLOR_BIT);
    }

    if (rt && rt->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        transition_image(cmd, rt->image, rt->layout,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_ASPECT_COLOR_BIT);
    }

    vkEndCommandBuffer(cmd);

    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                      VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSemaphore render_done = VK_NULL_HANDLE;
    if (do_present) {
        render_done = render_finished_semaphores_[img_idx];
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &f.image_available;
        si.pWaitDstStageMask = &wait_stage;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &render_done;
    }

    if (vkQueueSubmit(graphics_queue_, 1, &si, f.in_flight) != VK_SUCCESS) {
        frame_active_ = false;
        return false;
    }

    if (do_present) {
        VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &render_done;
        pi.swapchainCount = 1;
        pi.pSwapchains = &swapchain_;
        pi.pImageIndices = &img_idx;
        VkResult pres = vkQueuePresentKHR(graphics_queue_, &pi);
        if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) {
            need_resize_ = true;
        }
    }

    if (used_readback) {
        vkWaitForFences(device_, 1, &f.in_flight, VK_TRUE, UINT64_MAX);
        const auto stats = FrameCapture::analyze_rgba8(static_cast<const uint8_t*>(readback_mapped_), src_w, src_h);
        if (out_stats) {
            *out_stats = stats;
        }
        const bool non_black = (stats.non_black_pixels > 0);
        if (out_captured_non_black) {
            *out_captured_non_black = non_black;
        }
        if (!capture_path.empty() && (non_black || !out_captured_non_black)) {
            FrameCapture::write_image(capture_path, static_cast<const uint8_t*>(readback_mapped_), src_w, src_h);
        }
    }

    frame_active_ = false;
    frame_slot_ = (frame_slot_ + 1U) % kFramesInFlight;
    return true;
}

void VulkanBackend::update_sampled_image_descriptor(uint32_t set_idx, uint32_t binding_idx, VkImageView view) {
    if (set_idx > 3 || view == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = descriptor_sets_[set_idx];
    w.dstBinding = 0;
    w.dstArrayElement = binding_idx;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
}

void VulkanBackend::update_vertex_stream_descriptor(uint32_t slot,
                                                    VkBuffer buf,
                                                    VkDeviceSize offset,
                                                    VkDeviceSize range) {
    if (slot >= 256 || buf == VK_NULL_HANDLE) {
        return;
    }
    VkDescriptorBufferInfo bi{buf, offset, std::max<VkDeviceSize>(range, 16U)};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = descriptor_sets_[5];
    w.dstBinding = 0;
    w.dstArrayElement = slot;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    w.pBufferInfo = &bi;
    vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
}

VkImageView VulkanBackend::dummy_image_view(uint32_t set_idx) const noexcept {
    return (set_idx < 4U) ? dummy_textures_[set_idx].view : VK_NULL_HANDLE;
}

uint32_t VulkanBackend::sampler_index_for(const xenos::DecodedTextureFetch& fetch) const noexcept {
    const uint32_t cx = encode_xenos_clamp_2bit(fetch.clamp_x);
    const uint32_t cy = encode_xenos_clamp_2bit(fetch.clamp_y);
    uint32_t flt = 0;
    if (fetch.mag_filter == 1U || fetch.mag_filter == 2U) flt |= 1U;
    if (fetch.min_filter == 1U || fetch.min_filter == 2U) flt |= 2U;
    return (cx << 4U) | (cy << 2U) | flt;
}

void VulkanBackend::bind_descriptor_sets_and_push(VkCommandBuffer cmd, const PushConstantsData& pc) {
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_,
                            0, 7, descriptor_sets_, 0, nullptr);
    vkCmdPushConstants(cmd, pipeline_layout_,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(PushConstantsData), &pc);
}

VkShaderModule VulkanBackend::get_or_create_shader_module(const ShaderEntry* entry, uint32_t spec_constants) {
    if (!entry || entry->spirv.empty()) {
        return VK_NULL_HANDLE;
    }
    ShaderModuleKey sk{entry, spec_constants};
    auto it = shader_modules_.find(sk);
    if (it != shader_modules_.end()) {
        return it->second;
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = entry->spirv.size() * sizeof(uint32_t);
    smci.pCode = entry->spirv.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(device_, &smci, nullptr, &mod) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    shader_modules_.emplace(sk, mod);
    return mod;
}

VkPipeline VulkanBackend::get_or_create_pipeline(const PipelineKey& key) {
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) {
        return it->second;
    }
    if (!key.vs) {
        return VK_NULL_HANDLE;
    }

    VkShaderModule vs_mod = get_or_create_shader_module(key.vs, 0);
    if (vs_mod == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    VkShaderModule ps_mod = VK_NULL_HANDLE;
    if (key.ps) {
        ps_mod = get_or_create_shader_module(key.ps, 0);
        if (ps_mod == VK_NULL_HANDLE) {
            return VK_NULL_HANDLE;
        }
    }

    const uint32_t spec_val = key.spec_constants;
    VkSpecializationMapEntry spec_map{0, 0, sizeof(uint32_t)};
    VkSpecializationInfo spec_info{1, &spec_map, sizeof(uint32_t), &spec_val};

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = "main";
    stages[0].pSpecializationInfo = &spec_info;

    uint32_t stage_count = 1;
    if (ps_mod != VK_NULL_HANDLE) {
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = ps_mod;
        stages[1].pName = "main";
        stages[1].pSpecializationInfo = &spec_info;
        stage_count = 2;
    }

    std::vector<VkVertexInputBindingDescription> vbinds;
    std::vector<VkVertexInputAttributeDescription> vattrs;
    for (uint32_t i = 0; i < key.vs->vertex_attrs.size(); ++i) {
        vbinds.push_back({i, 16, VK_VERTEX_INPUT_RATE_VERTEX});
        vattrs.push_back({key.vs->vertex_attrs[i].vk_location, i, VK_FORMAT_R32G32B32A32_SFLOAT, 0});
    }

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = static_cast<uint32_t>(vbinds.size());
    vi.pVertexBindingDescriptions = vbinds.data();
    vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(vattrs.size());
    vi.pVertexAttributeDescriptions = vattrs.data();

    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = key.topology;
    ia.primitiveRestartEnable = VK_FALSE;

    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = key.cull_mode;
    rs.frontFace = key.front_face;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    ds.depthTestEnable = key.depth_test ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = key.depth_write ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = key.depth_compare;

    VkPipelineColorBlendAttachmentState cba{};
    cba.blendEnable = key.blend_enable ? VK_TRUE : VK_FALSE;
    cba.srcColorBlendFactor = key.src_color;
    cba.dstColorBlendFactor = key.dst_color;
    cba.colorBlendOp = key.color_op;
    cba.srcAlphaBlendFactor = key.src_alpha;
    cba.dstAlphaBlendFactor = key.dst_alpha;
    cba.alphaBlendOp = key.alpha_op;
    cba.colorWriteMask = key.color_write_mask;

    std::vector<VkPipelineColorBlendAttachmentState> cbas(key.color_attachment_count, cba);
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = static_cast<uint32_t>(cbas.size());
    cb.pAttachments = cbas.data();

    const VkDynamicState dyn_states[3] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    };
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dyn.dynamicStateCount = 3;
    dyn.pDynamicStates = dyn_states;

    std::vector<VkFormat> color_fmts(key.color_attachment_count, VK_FORMAT_R8G8B8A8_UNORM);
    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rend.colorAttachmentCount = static_cast<uint32_t>(color_fmts.size());
    rend.pColorAttachmentFormats = color_fmts.data();
    if (key.has_depth_attachment) {
        rend.depthAttachmentFormat = depth_format_;
        rend.stencilAttachmentFormat = depth_format_;
    }

    VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpci.pNext = &rend;
    gpci.stageCount = stage_count;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vp;
    gpci.pRasterizationState = &rs;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = pipeline_layout_;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe) != VK_SUCCESS) {
        log::error("vkCreateGraphicsPipelines failed (vs=%s, ps=%s)",
                   key.vs->id.c_str(), key.ps->id.c_str());
        return VK_NULL_HANDLE;
    }
    pipelines_.emplace(key, pipe);
    return pipe;
}

}  // namespace wakfu
