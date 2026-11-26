#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "gpu/frame_capture.h"
#include "gpu/shader_cache.h"
#include "gpu/texture_cache.h"
#include "gpu/xenos_regs.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace wakfu {

class GuestMemory;

struct PipelineKey {
    const ShaderEntry* vs = nullptr;
    const ShaderEntry* ps = nullptr;
    uint32_t spec_constants = 0;
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkCullModeFlags cull_mode = VK_CULL_MODE_NONE;
    VkFrontFace front_face = VK_FRONT_FACE_CLOCKWISE;
    bool depth_test = false;
    bool depth_write = false;
    VkCompareOp depth_compare = VK_COMPARE_OP_LESS_OR_EQUAL;
    bool stencil_enable = false;
    bool blend_enable = false;
    VkBlendFactor src_color = VK_BLEND_FACTOR_ONE;
    VkBlendFactor dst_color = VK_BLEND_FACTOR_ZERO;
    VkBlendOp color_op = VK_BLEND_OP_ADD;
    VkBlendFactor src_alpha = VK_BLEND_FACTOR_ONE;
    VkBlendFactor dst_alpha = VK_BLEND_FACTOR_ZERO;
    VkBlendOp alpha_op = VK_BLEND_OP_ADD;
    uint8_t color_write_mask = 0xF;
    uint8_t color_attachment_count = 1;
    bool has_depth_attachment = true;

    bool operator==(const PipelineKey& o) const noexcept {
        return vs == o.vs && ps == o.ps && spec_constants == o.spec_constants &&
               topology == o.topology && cull_mode == o.cull_mode && front_face == o.front_face &&
               depth_test == o.depth_test && depth_write == o.depth_write &&
               depth_compare == o.depth_compare && stencil_enable == o.stencil_enable &&
               blend_enable == o.blend_enable && src_color == o.src_color &&
               dst_color == o.dst_color && color_op == o.color_op &&
               src_alpha == o.src_alpha && dst_alpha == o.dst_alpha &&
               alpha_op == o.alpha_op && color_write_mask == o.color_write_mask &&
               color_attachment_count == o.color_attachment_count &&
               has_depth_attachment == o.has_depth_attachment;
    }
};

struct PipelineKeyHash {
    size_t operator()(const PipelineKey& k) const noexcept;
};

struct EdramAttachment {
    uint64_t key = 0;
    uint32_t edram_tiles = 0;
    uint32_t width = 1280;
    uint32_t height = 720;
    uint32_t guest_width = 0;
    uint32_t guest_height = 0;
    float scale = 1.0f;
    bool is_depth = false;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct RingAllocation {
    void* cpu_ptr = nullptr;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceAddress device_address = 0;
};

struct PushConstantsData {
    uint64_t vertex_shader_constants;
    uint64_t pixel_shader_constants;
    uint64_t shared_constants;
};

struct VulkanOptions {
    bool vsync = true;
    bool fxaa = false;
    uint32_t anisotropic_filtering = 0U;  // 0 (Off), 4, 8, 16
    bool maintain_aspect_16_9 = true;
    bool show_fps = false;
};

class VulkanBackend {
public:
    static constexpr uint32_t kFramesInFlight = 2;
    static constexpr VkDeviceSize kUploadRingSize = 32ULL * 1024ULL * 1024ULL;

    VulkanBackend() = default;
    ~VulkanBackend();

    VulkanBackend(const VulkanBackend&) = delete;
    VulkanBackend& operator=(const VulkanBackend&) = delete;

    bool initialize(HWND hwnd,
                    HINSTANCE hinstance,
                    uint32_t width,
                    uint32_t height,
                    GuestMemory* mem,
                    bool enable_validation,
                    const VulkanOptions& opts = VulkanOptions{});
    void shutdown();

    void handle_resize(uint32_t width, uint32_t height);
    void set_minimized(bool minimized) noexcept {
        minimized_.store(minimized, std::memory_order_relaxed);
    }
    void set_show_fps(bool enabled) noexcept {
        show_fps_.store(enabled, std::memory_order_release);
    }
    bool show_fps() const noexcept {
        return show_fps_.load(std::memory_order_acquire);
    }

    bool begin_frame();
    VkCommandBuffer current_cmd() const noexcept { return frames_[frame_slot_].cmd; }
    bool frame_active() const noexcept { return frame_active_; }

    // Suballocation inside the active frame's BDA upload ring buffer.
    bool alloc_upload(size_t size, size_t alignment, RingAllocation& out_alloc);

    // Register transient buffer to be freed safely after current frame fence completes.
    void defer_buffer_free(VkBuffer buf, VkDeviceMemory mem);

    // Dynamic rendering helpers
    EdramAttachment* ensure_color_target(uint32_t edram_tiles, uint32_t width, uint32_t height, float scale = 1.0f);
    EdramAttachment* ensure_depth_target(uint32_t edram_tiles, uint32_t width, uint32_t height, float scale = 1.0f);
    void begin_rendering_if_needed(EdramAttachment* color,
                                   EdramAttachment* depth,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t color_count = 1,
                                   EdramAttachment* color1 = nullptr);
    void end_rendering_if_active();

    void clear_targets(EdramAttachment* color,
                       EdramAttachment* depth,
                       bool clear_color,
                       const float clear_rgba[4],
                       bool clear_depth,
                       float clear_depth_val,
                       uint32_t clear_stencil_val,
                       const VkRect2D& rect);

    void resolve_edram_to_texture(EdramAttachment* src,
                                  uint32_t dst_phys,
                                  uint32_t dst_full_width,
                                  uint32_t dst_full_height,
                                  uint32_t src_w,
                                  uint32_t src_h,
                                  uint32_t dst_x,
                                  uint32_t dst_y,
                                  uint32_t xenos_format,
                                  uint32_t dst_swizzle,
                                  uint32_t guest_full_width = 0U,
                                  uint32_t guest_full_height = 0U);

    void resolve_edram_depth_to_texture(EdramAttachment* src_depth,
                                        uint32_t dst_phys,
                                        uint32_t dst_full_width,
                                        uint32_t dst_full_height,
                                        uint32_t src_w,
                                        uint32_t src_h,
                                        uint32_t dst_x,
                                        uint32_t dst_y,
                                        uint32_t xenos_format,
                                        uint32_t guest_full_width = 0U,
                                        uint32_t guest_full_height = 0U);

    bool present_and_capture(uint32_t front_phys,
                             bool capture_this_frame,
                             const std::filesystem::path& capture_path,
                             bool* out_captured_non_black,
                             FrameImageStats* out_stats);

    // Descriptor & pipeline helpers used by TextureCache and Pm4Processor
    void transition_image(VkCommandBuffer cmd,
                          VkImage image,
                          VkImageLayout& current_layout,
                          VkImageLayout new_layout,
                          VkImageAspectFlags aspect,
                          uint32_t layer_count = 1);

    bool create_buffer(VkDeviceSize size,
                       VkBufferUsageFlags usage,
                       VkMemoryPropertyFlags props,
                       VkBuffer& out_buf,
                       VkDeviceMemory& out_mem,
                       VkDeviceAddress* out_bda = nullptr);

    bool create_image(uint32_t width,
                      uint32_t height,
                      uint32_t depth,
                      uint32_t array_layers,
                      VkImageType type,
                      VkFormat format,
                      VkImageUsageFlags usage,
                      VkImageCreateFlags flags,
                      VkImage& out_image,
                      VkDeviceMemory& out_mem);

    void update_sampled_image_descriptor(uint32_t set_idx, uint32_t binding_idx, VkImageView view);
    void update_vertex_stream_descriptor(uint32_t slot, VkBuffer buf, VkDeviceSize offset, VkDeviceSize range);
    VkImageView dummy_image_view(uint32_t set_idx) const noexcept;

    VkPipeline get_or_create_pipeline(const PipelineKey& key);

    uint32_t sampler_index_for(const xenos::DecodedTextureFetch& fetch) const noexcept;
    void bind_descriptor_sets_and_push(VkCommandBuffer cmd, const PushConstantsData& pc);

    VkDevice device() const noexcept { return device_; }
    VkPhysicalDevice physical_device() const noexcept { return physical_device_; }
    TextureCache& texture_cache() noexcept { return texture_cache_; }
    bool depth_linear_filter_supported() const noexcept { return depth_linear_filter_supported_; }

    bool validation_enabled() const noexcept { return validation_enabled_; }
    uint64_t validation_errors() const noexcept {
        return validation_errors_.load(std::memory_order_acquire);
    }
    uint64_t validation_warnings() const noexcept {
        return validation_warnings_.load(std::memory_order_acquire);
    }
    size_t pipeline_count() const noexcept { return pipelines_.size(); }
    uint32_t swapchain_width() const noexcept { return swapchain_extent_.width; }
    uint32_t swapchain_height() const noexcept { return swapchain_extent_.height; }

private:
    struct FrameSync {
        VkCommandPool cmd_pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkSemaphore image_available = VK_NULL_HANDLE;
        VkFence in_flight = VK_NULL_HANDLE;

        VkBuffer upload_buf = VK_NULL_HANDLE;
        VkDeviceMemory upload_mem = VK_NULL_HANDLE;
        uint8_t* upload_mapped = nullptr;
        VkDeviceAddress upload_bda = 0;
        VkDeviceSize upload_cursor = 0;

        struct DeferredBuffer {
            VkBuffer buf;
            VkDeviceMemory mem;
        };
        std::vector<DeferredBuffer> deferred_buffers;
    };

    static VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(
        VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT type,
        const VkDebugUtilsMessengerCallbackDataEXT* data,
        void* user_data);

    bool create_instance(bool enable_validation);
    bool create_surface_and_device(HWND hwnd, HINSTANCE hinstance);
    bool create_swapchain(uint32_t width, uint32_t height);
    void destroy_swapchain();
    bool create_descriptors_and_defaults();
    bool create_fxaa_resources();
    void destroy_fxaa_resources();
    bool ensure_fxaa_target(uint32_t width, uint32_t height);
    bool create_frame_resources();
    uint32_t find_memory_type(uint32_t type_bits, VkMemoryPropertyFlags props) const;
    VkShaderModule get_or_create_shader_module(const ShaderEntry* entry, uint32_t spec_constants);

    HWND hwnd_ = nullptr;
    VulkanOptions opts_{};
    bool validation_enabled_ = false;
    bool sampler_anisotropy_supported_ = false;
    float max_sampler_anisotropy_ = 1.0f;
    std::atomic<bool> minimized_{false};
    std::atomic<uint64_t> validation_errors_{0};
    std::atomic<uint64_t> validation_warnings_{0};
    std::atomic<uint32_t> validation_log_count_{0};

    VkInstance instance_ = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    uint32_t graphics_family_ = 0;
    VkQueue graphics_queue_ = VK_NULL_HANDLE;

    VkFormat swapchain_format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkFormat depth_format_ = VK_FORMAT_D24_UNORM_S8_UINT;
    bool depth_linear_filter_supported_ = false;
    VkExtent2D swapchain_extent_{1280, 720};
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    std::vector<VkImage> swapchain_images_;
    std::vector<VkImageLayout> swapchain_layouts_;
    std::vector<VkSemaphore> render_finished_semaphores_;

    VkDescriptorPool descriptor_pool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layouts_[7]{};
    VkDescriptorSet descriptor_sets_[7]{};
    VkPipelineLayout pipeline_layout_ = VK_NULL_HANDLE;

    VkSampler samplers_[64]{};
    VkBuffer dummy_ssbo_ = VK_NULL_HANDLE;
    VkDeviceMemory dummy_ssbo_mem_ = VK_NULL_HANDLE;
    struct DummyTex {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
    };
    DummyTex dummy_textures_[4]{};  // 1D, 2D, 3D, Cube

    FrameSync frames_[kFramesInFlight]{};
    uint32_t frame_slot_ = 0;
    bool frame_active_ = false;
    bool need_resize_ = false;
    uint32_t pending_w_ = 1280;
    uint32_t pending_h_ = 720;

    bool in_rendering_ = false;
    EdramAttachment* active_color_ = nullptr;
    EdramAttachment* active_color1_ = nullptr;
    EdramAttachment* active_depth_ = nullptr;
    uint32_t active_color_count_ = 0;
    EdramAttachment* last_color_target_ = nullptr;
    uint32_t active_rt_w_ = 1280;
    uint32_t active_rt_h_ = 720;

    std::unordered_map<uint64_t, EdramAttachment> edram_colors_;
    std::unordered_map<uint64_t, EdramAttachment> edram_depths_;

    struct ShaderModuleKey {
        const ShaderEntry* entry;
        uint32_t spec;
        bool operator==(const ShaderModuleKey& o) const noexcept {
            return entry == o.entry && spec == o.spec;
        }
    };
    struct ShaderModuleKeyHash {
        size_t operator()(const ShaderModuleKey& k) const noexcept {
            return std::hash<const void*>{}(k.entry) ^ (std::hash<uint32_t>{}(k.spec) << 1);
        }
    };
    std::unordered_map<ShaderModuleKey, VkShaderModule, ShaderModuleKeyHash> shader_modules_;
    std::unordered_map<PipelineKey, VkPipeline, PipelineKeyHash> pipelines_;

    TextureCache texture_cache_;

    VkBuffer readback_buf_ = VK_NULL_HANDLE;
    VkDeviceMemory readback_mem_ = VK_NULL_HANDLE;
    void* readback_mapped_ = nullptr;
    size_t readback_cap_ = 0;

    VkSampler fxaa_sampler_ = VK_NULL_HANDLE;
    VkDescriptorPool fxaa_desc_pool_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout fxaa_desc_layout_ = VK_NULL_HANDLE;
    VkDescriptorSet fxaa_desc_sets_[kFramesInFlight]{};
    VkPipelineLayout fxaa_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline fxaa_pipeline_ = VK_NULL_HANDLE;
    VkImage fxaa_image_ = VK_NULL_HANDLE;
    VkDeviceMemory fxaa_memory_ = VK_NULL_HANDLE;
    VkImageView fxaa_view_ = VK_NULL_HANDLE;
    VkImageLayout fxaa_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    uint32_t fxaa_w_ = 0;
    uint32_t fxaa_h_ = 0;

    std::atomic<bool> show_fps_{false};
    VkImage fps_hud_image_ = VK_NULL_HANDLE;
    VkDeviceMemory fps_hud_memory_ = VK_NULL_HANDLE;
    VkImageLayout fps_hud_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    bool fps_hud_time_init_ = false;
    bool fps_hud_has_pixels_ = false;
    std::chrono::steady_clock::time_point fps_last_sample_time_{};
    uint32_t fps_frames_accum_ = 0U;
    uint32_t fps_display_val_ = 0U;
    float fps_ms_val_ = 0.0f;

    bool update_fps_hud_image(VkCommandBuffer cmd);

    bool initialized_ = false;
};

}  // namespace wakfu
