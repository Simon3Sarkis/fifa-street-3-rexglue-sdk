#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/graphics/pipeline/shader/spirv_translator.h>
#include <rex/hash.h>
#include <rex/platform.h>
#include <rex/thread.h>
#include <rex/graphics/primitive_processor.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/vulkan/render_target_cache.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/graphics/xenos.h>
#include <rex/ui/vulkan/api.h>

namespace rex::graphics::vulkan {

class VulkanCommandProcessor;

// TODO(Triang3l): Create a common base for both the Vulkan and the Direct3D
// implementations.
class VulkanPipelineCache {
 public:
  static constexpr size_t kLayoutUIDEmpty = 0;

  class PipelineLayoutProvider {
   public:
    virtual ~PipelineLayoutProvider() {}
    virtual VkPipelineLayout GetPipelineLayout() const = 0;

   protected:
    PipelineLayoutProvider() = default;
  };

  VulkanPipelineCache(VulkanCommandProcessor& command_processor, const RegisterFile& register_file,
                      VulkanRenderTargetCache& render_target_cache,
                      VkShaderStageFlags guest_shader_vertex_stages);
  ~VulkanPipelineCache();

  bool Initialize();
  void Shutdown();
  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking);
  void ShutdownShaderStorage();
  void EndSubmission();

  // For the command processor: remembers what was loaded from the address.
  VulkanShader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                           const uint32_t* host_address, uint32_t dword_count);
  VulkanShader* LoadShader(xenos::ShaderType shader_type, const uint32_t* host_address,
                           uint32_t dword_count);
  // Analyze shader microcode on the translator thread.
  void AnalyzeShaderUcode(Shader& shader) { shader.AnalyzeUcode(ucode_disasm_buffer_); }

  // Retrieves the shader modification for the current state. The shader must
  // have microcode analyzed.
  SpirvShaderTranslator::Modification GetCurrentVertexShaderModification(
      const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
      uint32_t interpolator_mask, bool ps_param_gen_used) const;
  SpirvShaderTranslator::Modification GetCurrentPixelShaderModification(
      const Shader& shader, uint32_t interpolator_mask, uint32_t param_gen_pos,
      reg::RB_DEPTHCONTROL normalized_depth_control) const;

  bool EnsureShadersTranslated(VulkanShader::VulkanTranslation* vertex_shader,
                               VulkanShader::VulkanTranslation* pixel_shader);
  // TODO(Triang3l): Return a deferred creation handle.
  bool ConfigurePipeline(
      VulkanShader::VulkanTranslation* vertex_shader, VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key, VkPipeline& pipeline_out,
      const PipelineLayoutProvider*& pipeline_layout_out, void** pipeline_handle_out = nullptr);
  bool IsCreatingPipelines() const;

  // A shader the guest has just created, before a draw uses it (from a game hook on the title's
  // shader creation). Any thread. The processor thread loads it at the next submission end, and
  // every stored pipeline description that was waiting for it (vulkan_pipeline_cache_file entries
  // whose shaders were not in the shader storage yet) is translated there and built on the
  // creation threads, so its first draw finds it ready.
  void PrepareGuestShader(xenos::ShaderType type, const uint32_t* ucode, uint32_t dword_count);
  // Loads the shaders handed to PrepareGuestShader now instead of at the next submission end, so a
  // draw in the very first frame after loading (before any submission has ended) finds them.
  void FlushPreparedShaders();
  // vulkan_offline_pipelines: a shader the guest loaded for a draw that no compile hook handed over
  // (a path the game's hooks don't see): start its libraries now, before its first draw.
  void PrepareLoadedShaderInBackground(VulkanShader& shader);

  // vulkan_offline_pipelines: guest pipelines depend only on the shaders and the render target
  // formats. Render state is dynamic (VK_EXT_extended_dynamic_state 1, 2, 3), and each pipeline
  // is fast-linked from graphics pipeline libraries (VK_EXT_graphics_pipeline_library) made per
  // shader, which are prepared for every stored shader at start. See NOTES.md of the
  // offline-shaders SDK branch.
  bool IsOffline() const { return offline_; }
  // vulkan_offline_vertex_fetch (with vulkan_offline_pipelines): vertex shaders are translated
  // with their vertex fetch fields cleared, the real fields read per draw from the system
  // constants, so one translation serves every vertex layout a title rewrites its vertex shaders
  // for.
  bool IsOfflineVertexFetch() const { return offline_vertex_fetch_; }
  bool IsOfflineVertexFetchBaked() const { return offline_vertex_fetch_baked_; }
  // vulkan_offline_param_gen_variants: pixel shaders also have a translation without the
  // per-draw pixel parameters, taken by draws that have none.
  bool IsOfflineParamGenVariants() const { return offline_param_gen_variants_; }
  // The shader translated in place of a vertex shader (analyzed), or nullptr to translate it as
  // it is (no vertex fetches, too many, or relative destinations). Processor thread, or start.
  VulkanShader* GetOfflineVertexFetchTemplate(VulkanShader& vertex_shader,
                                              bool analyze_template = true);
  // The dynamic part of the state of the pipeline last returned by ConfigurePipeline, for the
  // command processor to set (only when IsOffline()).
  struct OfflineDynamicState {
    VkCullModeFlags cull_mode = VK_CULL_MODE_NONE;
    VkFrontFace front_face = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    VkPrimitiveTopology primitive_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkBool32 primitive_restart = VK_FALSE;
    VkBool32 rasterizer_discard = VK_FALSE;
    VkBool32 depth_bias_enable = VK_FALSE;
    VkBool32 depth_test = VK_FALSE;
    VkBool32 depth_write = VK_FALSE;
    VkCompareOp depth_compare = VK_COMPARE_OP_ALWAYS;
    VkBool32 stencil_test = VK_FALSE;
    // Front, back: fail, pass, depth fail, compare.
    uint32_t stencil_ops[2][4] = {};
    // Only used where the device has them as dynamic state.
    VkPolygonMode polygon_mode = VK_POLYGON_MODE_FILL;
    VkBool32 depth_clamp = VK_FALSE;
    VkSampleCountFlagBits rasterization_samples = VK_SAMPLE_COUNT_1_BIT;
    VkSampleMask sample_mask = UINT32_MAX;
    uint32_t color_attachment_count = 0;
    VkBool32 blend_enable[xenos::kMaxColorRenderTargets] = {};
    VkColorBlendEquationEXT blend_equation[xenos::kMaxColorRenderTargets] = {};
    VkColorComponentFlags color_write_mask[xenos::kMaxColorRenderTargets] = {};
  };
  const OfflineDynamicState& offline_dynamic_state() const { return offline_dynamic_state_; }
  bool offline_dynamic_polygon_mode() const { return offline_dynamic_polygon_mode_; }
  bool offline_dynamic_depth_clamp() const { return offline_dynamic_depth_clamp_; }
  bool offline_dynamic_samples() const { return offline_dynamic_samples_; }
  bool offline_dynamic_sample_mask() const { return offline_dynamic_sample_mask_; }
  bool offline_dynamic_blend() const { return offline_dynamic_blend_; }
  // Interpolators a vertex shader passes on in the offline mode (all it writes, 0...N-1).
  static uint32_t GetOfflineVertexShaderInterpolatorCount(const Shader& vertex_shader) {
    uint32_t written = vertex_shader.writes_interpolators();
    return written ? 32 - rex::lzcnt(written) : 0;
  }
  // Counters for the "pipeline builds during play" measurement (offline mode).
  struct OfflineStats {
    std::atomic<uint64_t> prepared_libraries{0};
    std::atomic<uint64_t> runtime_libraries{0};
    std::atomic<uint64_t> runtime_library_us{0};
    std::atomic<uint64_t> links{0};
    std::atomic<uint64_t> link_us{0};
    std::atomic<uint64_t> link_max_us{0};
    std::atomic<uint64_t> optimized_links{0};
    std::atomic<uint64_t> optimized_link_us{0};
    std::atomic<uint64_t> runtime_translations{0};
    std::atomic<uint64_t> background_waits{0};
    // vulkan_offline_lto_background: optimised links made on a background thread.
    std::atomic<uint64_t> background_optimized_links{0};
    std::atomic<uint64_t> background_optimized_link_us{0};
  };
  const OfflineStats& offline_stats() const { return offline_stats_; }
  // Offline mode: make the libraries of a shader the game hands over while running (see
  // IGraphicsSystem shader preparation), on the calling thread. Returns the number made.
  uint32_t PrepareOfflineShaderNow(VulkanShader& shader);
  // vulkan_offline_pipelines: makes the pipeline libraries of a shader the game created on the
  // background thread (vulkan_offline_background), or now. Processor thread.
  void PrepareOfflineShaderInBackground(VulkanShader& shader);
  // Waits until the background thread is done with the shader, if it's working on it. Before
  // the processor thread touches the shader's translations.
  void WaitForOfflineShaderPrepared(VulkanShader& shader) {
    if (shader.offline_preparing().load(std::memory_order_acquire)) {
      WaitForOfflineShaderPreparedSlow(shader);
    }
  }
  void GetPipelineAndLayoutByHandle(void* handle, VkPipeline& pipeline_out,
                                    const PipelineLayoutProvider*& pipeline_layout_out,
                                    bool* is_placeholder_out = nullptr) const;

 private:
  REXPACKEDSTRUCT(ShaderStoredHeader, {
    uint64_t ucode_data_hash;

    uint32_t ucode_dword_count : 31;
    xenos::ShaderType type : 1;

    static constexpr uint32_t kVersion = 0x20201219;
  });

  enum class PipelineGeometryShader : uint32_t {
    kNone,
    kPointList,
    kRectangleList,
    kQuadList,
  };

  enum class PipelinePrimitiveTopology : uint32_t {
    kPointList,
    kLineList,
    kLineStrip,
    kTriangleList,
    kTriangleStrip,
    kTriangleFan,
    kLineListWithAdjacency,
    kPatchList,
  };

  enum class PipelinePolygonMode : uint32_t {
    kFill,
    kLine,
    kPoint,
  };

  enum class PipelineBlendFactor : uint32_t {
    kZero,
    kOne,
    kSrcColor,
    kOneMinusSrcColor,
    kDstColor,
    kOneMinusDstColor,
    kSrcAlpha,
    kOneMinusSrcAlpha,
    kDstAlpha,
    kOneMinusDstAlpha,
    kConstantColor,
    kOneMinusConstantColor,
    kConstantAlpha,
    kOneMinusConstantAlpha,
    kSrcAlphaSaturate,
  };

  // Update PipelineDescription::kVersion if anything is changed!
  REXPACKEDSTRUCT(PipelineRenderTarget, {
    PipelineBlendFactor src_color_blend_factor : 4;  // 4
    PipelineBlendFactor dst_color_blend_factor : 4;  // 8
    xenos::BlendOp color_blend_op : 3;               // 11
    PipelineBlendFactor src_alpha_blend_factor : 4;  // 15
    PipelineBlendFactor dst_alpha_blend_factor : 4;  // 19
    xenos::BlendOp alpha_blend_op : 3;               // 22
    uint32_t color_write_mask : 4;                   // 26
  });

  REXPACKEDSTRUCT(PipelineDescription, {
    uint64_t vertex_shader_hash;
    uint64_t vertex_shader_modification;
    // 0 if no pixel shader.
    uint64_t pixel_shader_hash;
    uint64_t pixel_shader_modification;
    VulkanRenderTargetCache::RenderPassKey render_pass_key;

    // Shader stages.
    PipelineGeometryShader geometry_shader : 2;  // 2
    // Input assembly.
    PipelinePrimitiveTopology primitive_topology : 3;  // 5
    uint32_t primitive_restart : 1;                    // 6
    xenos::TessellationMode tessellation_mode : 2;     // 8
    // Rasterization.
    uint32_t depth_clamp_enable : 1;       // 9
    PipelinePolygonMode polygon_mode : 2;  // 11
    uint32_t cull_front : 1;               // 12
    uint32_t cull_back : 1;                // 13
    uint32_t front_face_clockwise : 1;     // 14
    uint32_t rasterizer_discard : 1;       // 15
    // Depth / stencil.
    uint32_t depth_write_enable : 1;                      // 16
    xenos::CompareFunction depth_compare_op : 3;          // 19
    uint32_t stencil_test_enable : 1;                     // 20
    xenos::StencilOp stencil_front_fail_op : 3;           // 23
    xenos::StencilOp stencil_front_pass_op : 3;           // 26
    xenos::StencilOp stencil_front_depth_fail_op : 3;     // 29
    xenos::CompareFunction stencil_front_compare_op : 3;  // 32
    xenos::StencilOp stencil_back_fail_op : 3;            // 35

    xenos::StencilOp stencil_back_pass_op : 3;           // 3
    xenos::StencilOp stencil_back_depth_fail_op : 3;     // 6
    xenos::CompareFunction stencil_back_compare_op : 3;  // 9
    uint32_t sample_rate_shading : 1;                    // 10
    // Fills the second 32 bits: MSVC pads here by itself, GCC and Clang on Linux don't, and the stored descriptions
    // (and their hashes) have to be the same on both.
    uint32_t : 19;

    // Filled only for the attachments present in the render pass object.
    PipelineRenderTarget render_targets[xenos::kMaxColorRenderTargets];

    // Including all the padding, for a stable hash.
    static constexpr uint32_t kVersion = 0x20260228;
    PipelineDescription() {
      Reset();
    }
    PipelineDescription(const PipelineDescription& description) {
      std::memcpy(this, &description, sizeof(*this));
    }
    PipelineDescription& operator=(const PipelineDescription& description) {
      std::memcpy(this, &description, sizeof(*this));
      return *this;
    }
    bool operator==(const PipelineDescription& description) const {
      return std::memcmp(this, &description, sizeof(*this)) == 0;
    }
    void Reset() {
      std::memset(this, 0, sizeof(*this));
    }
    uint64_t GetHash() const {
      return XXH3_64bits(this, sizeof(*this));
    }
    struct Hasher {
      size_t operator()(const PipelineDescription& description) const {
        return size_t(description.GetHash());
      }
    };
  });
  static_assert(sizeof(PipelineDescription) == 60, "stored on disk: the same on every platform");
  REXPACKEDSTRUCT(PipelineStoredDescription, {
    uint64_t description_hash;
    PipelineDescription description;
  });

  struct Pipeline {
    std::atomic<VkPipeline> pipeline{VK_NULL_HANDLE};
    // The layouts are owned by the VulkanCommandProcessor, and must not be
    // destroyed by it while the pipeline cache is active.
    std::atomic<const PipelineLayoutProvider*> pipeline_layout{nullptr};
    std::atomic<bool> is_placeholder{false};
    // Queued or being built ahead of its first draw (PrepareGuestShader).
    std::atomic<bool> early_building{false};
    Pipeline() = default;
    Pipeline(const PipelineLayoutProvider* pipeline_layout_provider)
        : pipeline_layout(pipeline_layout_provider) {}
    Pipeline(const Pipeline& other)
        : pipeline(other.pipeline.load(std::memory_order_acquire)),
          pipeline_layout(other.pipeline_layout.load(std::memory_order_acquire)),
          is_placeholder(other.is_placeholder.load(std::memory_order_acquire)),
          early_building(other.early_building.load(std::memory_order_acquire)) {}
    Pipeline& operator=(const Pipeline& other) {
      if (this == &other) {
        return *this;
      }
      pipeline.store(other.pipeline.load(std::memory_order_acquire), std::memory_order_release);
      pipeline_layout.store(other.pipeline_layout.load(std::memory_order_acquire),
                            std::memory_order_release);
      is_placeholder.store(other.is_placeholder.load(std::memory_order_acquire),
                           std::memory_order_release);
      early_building.store(other.early_building.load(std::memory_order_acquire),
                           std::memory_order_release);
      return *this;
    }
  };

  // Description that can be passed from the command processor thread to the
  // creation threads, with everything needed from caches pre-looked-up.
  struct PipelineCreationArguments {
    uint8_t priority = 0;
    std::pair<const PipelineDescription, Pipeline>* pipeline = nullptr;
    const PipelineLayoutProvider* pipeline_layout = nullptr;
    // Guest shader translation (VS or TES depending on host vertex type).
    const VulkanShader::VulkanTranslation* vertex_shader = nullptr;
    const VulkanShader::VulkanTranslation* pixel_shader = nullptr;
    // Non-guest stages for tessellation.
    VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
    VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
    uint32_t tessellation_patch_control_points = 0;
    VkShaderModule geometry_shader = VK_NULL_HANDLE;
    // VK_NULL_HANDLE when dynamic rendering is used.
    VkRenderPass render_pass = VK_NULL_HANDLE;
  };
  struct PipelineCreationArgumentsPriorityComparator {
    bool operator()(const PipelineCreationArguments& a, const PipelineCreationArguments& b) const {
      return a.priority < b.priority;
    }
  };

  union TessellationControlShaderKey {
    uint32_t key;
    struct {
      Shader::HostVertexShaderType host_vertex_shader_type : Shader::kHostVertexShaderTypeBitCount;
      xenos::TessellationMode tessellation_mode : 2;
    };

    TessellationControlShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const TessellationControlShaderKey& key) const {
        return std::hash<uint32_t>{}(key.key);
      }
    };
    bool operator==(const TessellationControlShaderKey& other_key) const {
      return key == other_key.key;
    }
  };

  union GeometryShaderKey {
    uint32_t key;
    struct {
      PipelineGeometryShader type : 2;
      uint32_t interpolator_count : 5;
      uint32_t user_clip_plane_count : 3;
      uint32_t user_clip_plane_cull : 1;
      uint32_t has_vertex_kill_and : 1;
      uint32_t has_point_size : 1;
      uint32_t has_point_coordinates : 1;
      // PA_CL_CLIP_CNTL::ps_ucp_mode for point primitives.
      uint32_t point_ps_ucp_mode : 2;
      // vulkan_offline_pipelines: point parameters at location xenos::kMaxInterpolators.
      uint32_t offline : 1;
    };

    GeometryShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const GeometryShaderKey& key) const {
        return std::hash<uint32_t>{}(key.key);
      }
    };
    bool operator==(const GeometryShaderKey& other_key) const { return key == other_key.key; }
    bool operator!=(const GeometryShaderKey& other_key) const { return !(*this == other_key); }
  };

  VulkanShader* LoadShader(xenos::ShaderType shader_type, const uint32_t* host_address,
                           uint32_t dword_count, uint64_t data_hash);

  // Can be called from multiple threads.
  bool TranslateAnalyzedShader(SpirvShaderTranslator& translator,
                               VulkanShader::VulkanTranslation& translation);

  void WritePipelineRenderTargetDescription(reg::RB_BLENDCONTROL blend_control, uint32_t write_mask,
                                            PipelineRenderTarget& render_target_out) const;
  bool GetCurrentStateDescription(
      const VulkanShader::VulkanTranslation* vertex_shader,
      const VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key,
      PipelineDescription& description_out) const;

  // Whether the pipeline for the given description is supported by the device.
  bool ArePipelineRequirementsMet(const PipelineDescription& description) const;

  static bool GetGeometryShaderKey(PipelineGeometryShader geometry_shader_type,
                                   SpirvShaderTranslator::Modification vertex_shader_modification,
                                   SpirvShaderTranslator::Modification pixel_shader_modification,
                                   GeometryShaderKey& key_out);
  static uint32_t GetTessellationPatchControlPointCount(
      Shader::HostVertexShaderType host_vertex_shader_type,
      xenos::TessellationMode tessellation_mode);
  VkShaderModule GetTessellationVertexShader(bool adaptive);
  VkShaderModule GetTessellationControlShader(Shader::HostVertexShaderType host_vertex_shader_type,
                                              xenos::TessellationMode tessellation_mode);
  VkShaderModule GetGeometryShader(GeometryShaderKey key);
  bool TryGetPipelineCreationArgumentsForDescription(
      const PipelineDescription& description,
      std::pair<const PipelineDescription, Pipeline>* pipeline,
      PipelineCreationArguments& creation_arguments, bool for_placeholder = false);

  // All the structures of a graphics pipeline creation, so its parts can also make the
  // vulkan_offline_pipelines libraries.
  struct PipelineCreateState {
    std::array<VkPipelineShaderStageCreateInfo, 5> shader_stages;
    uint32_t shader_stage_count = 0;
    VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
    VkPipelineInputAssemblyStateCreateInfo input_assembly_state = {};
    VkPipelineViewportStateCreateInfo viewport_state = {};
    VkPipelineRasterizationStateCreateInfo rasterization_state = {};
    VkSampleMask sample_mask = UINT32_MAX;
    VkPipelineMultisampleStateCreateInfo multisample_state = {};
    VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
    VkPipelineColorBlendStateCreateInfo color_blend_state = {};
    VkPipelineColorBlendAttachmentState color_blend_attachments[xenos::kMaxColorRenderTargets] = {};
    std::array<VkDynamicState, 40> dynamic_states;
    VkPipelineDynamicStateCreateInfo dynamic_state = {};
    VkPipelineTessellationStateCreateInfo tessellation_state = {};
    VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
    VkFormat color_attachment_formats[xenos::kMaxColorRenderTargets] = {};
    VkGraphicsPipelineCreateInfo pipeline_create_info = {};
    bool use_dynamic_rendering = false;
  };
  bool BuildPipelineCreateState(const PipelineDescription& description,
                                const PipelineCreationArguments& creation_arguments,
                                VkShaderModule fragment_shader_override, PipelineCreateState& st);

  // vulkan_offline_pipelines.
  enum class OfflineLibraryType : uint32_t {
    kVertexInput,
    kPreRasterization,
    kFragmentShader,
    kFragmentOutput,
    kCount,
  };
  struct OfflineLibrary {
    std::once_flag once;
    VkPipeline pipeline = VK_NULL_HANDLE;
  };
  void AppendOfflineDynamicStates(VkDynamicState* states, uint32_t& count) const;
  void StripOfflineDescription(PipelineDescription& description) const;
  void FillOfflineDynamicState(const PipelineDescription& full_description);
  // The key of a library: the full description with everything that library doesn't use cleared.
  PipelineDescription GetOfflineLibraryKey(OfflineLibraryType type,
                                           const PipelineDescription& full_description) const;
  // Thread-safe: creates the library if not done yet (waits if another thread is creating it).
  VkPipeline GetOrCreateOfflineLibrary(OfflineLibraryType type,
                                       const PipelineDescription& full_description,
                                       const PipelineCreationArguments& creation_arguments,
                                       bool during_play);
  bool LinkOfflinePipeline(const PipelineDescription& full_description,
                           std::pair<const PipelineDescription, Pipeline>& pipeline);
  bool ConfigureOfflinePipeline(
      VulkanShader::VulkanTranslation* vertex_shader, VulkanShader::VulkanTranslation* pixel_shader,
      const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
      reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
      VulkanRenderTargetCache::RenderPassKey render_pass_key, VkPipeline& pipeline_out,
      const PipelineLayoutProvider*& pipeline_layout_out, void** pipeline_handle_out);
  // Predicted modifications of a shader for the offline preparation.
  void GetOfflinePredictedModifications(const Shader& shader,
                                        std::vector<uint64_t>& modifications_out) const;
  // Prepares the libraries of every loaded shader, on several threads (blocking).
  void PrepareOfflineLibraries(const std::vector<PipelineStoredDescription>& stored_pipelines);
  uint32_t PrepareOfflineShader(VulkanShader& shader, SpirvShaderTranslator& translator,
                                string::StringBuffer& disasm_buffer, bool during_play);
  VkPipelineLayout GetOfflineLibraryLayout(bool is_vertex, size_t texture_count,
                                           size_t sampler_count);
  bool offline_ = false;
  bool offline_vertex_fetch_ = false;
  bool offline_vertex_fetch_baked_ = false;
  // vulkan_offline_stored_centroid_masks: per pixel shader, the centroid masks (of the offline
  // translation's inputs) the stored pipeline descriptions had with SQ_INTERPOLATOR_CNTL
  // "centers and centroids" patterns. Filled before the preparation, read-only afterwards.
  std::unordered_map<uint64_t, std::vector<uint32_t>> offline_stored_centroid_masks_;
  void CollectOfflineStoredCentroidMasks(const std::vector<PipelineStoredDescription>& stored);
  bool offline_param_gen_variants_ = false;
  void WaitForOfflineShaderPreparedSlow(VulkanShader& shader);
  void OfflineBackgroundThread();
  void ShutdownOfflineBackground();
  std::vector<std::unique_ptr<rex::thread::Thread>> offline_background_threads_;
  std::mutex offline_background_mutex_;
  std::condition_variable offline_background_cond_;
  std::deque<VulkanShader*> offline_background_queue_;
  bool offline_background_shutdown_ = false;
  // vulkan_offline_lto_background: optimised links waiting for a background thread, and the ones
  // made, for the GPU thread to swap in (the fast link they replace is destroyed after its last
  // submission).
  struct OfflineOptimizedLink {
    Pipeline* pipeline;
    VkPipeline libraries[size_t(OfflineLibraryType::kCount)];
    VkPipelineLayout layout;
    uint64_t vertex_shader_hash;
    uint64_t pixel_shader_hash;
    uint32_t render_pass_key;
    VkPipeline linked;
  };
  std::deque<OfflineOptimizedLink> offline_optimized_link_queue_;
  std::vector<OfflineOptimizedLink> offline_optimized_links_done_;
  std::atomic<bool> offline_optimized_links_done_pending_{false};
  bool offline_lto_background_ = false;
  // With offline_background_mutex_ held.
  void StartOfflineBackgroundThreadsLocked();
  void MakeOfflineOptimizedLink(OfflineOptimizedLink& link);
  // GPU thread.
  void SwapInOfflineOptimizedLinks();
  uint64_t offline_vertex_fetch_template_count_ = 0;
  // Vertex shaders with vertex fetches that keep a translation per vertex layout (more than
  // kMaxRuntimeVertexFetchSlots fetches, or a relative destination register).
  uint64_t offline_vertex_fetch_fallback_count_ = 0;
  bool offline_dynamic_polygon_mode_ = false;
  bool offline_dynamic_depth_clamp_ = false;
  bool offline_dynamic_samples_ = false;
  bool offline_dynamic_sample_mask_ = false;
  bool offline_dynamic_blend_ = false;
  bool offline_amd_lto_ = false;
  OfflineDynamicState offline_dynamic_state_;
  OfflineStats offline_stats_;
  std::mutex offline_libraries_mutex_;
  std::unordered_map<PipelineDescription, std::unique_ptr<OfflineLibrary>,
                     PipelineDescription::Hasher>
      offline_libraries_[size_t(OfflineLibraryType::kCount)];
  // Serializes the caches shared with the command processor (descriptor set and pipeline layouts,
  // geometry shaders) while several threads prepare libraries.
  std::recursive_mutex offline_shared_caches_mutex_;
  std::unordered_map<uint64_t, VkPipelineLayout> offline_library_layouts_;

  // Can be called from creation threads - all needed data must be fully set up
  // at the point of the call: shaders must be translated, and the pipeline
  // layout and render pass object (unless dynamic rendering is used) must be
  // available.
  bool EnsurePipelineCreated(const PipelineCreationArguments& creation_arguments,
                             VkShaderModule fragment_shader_override = VK_NULL_HANDLE);
  void CreationThread(size_t thread_index);
  void CreateQueuedPipelinesOnProcessorThread();
  void ProcessDeferredPipelineDestructions(bool force_all);

  VulkanCommandProcessor& command_processor_;
  const RegisterFile& register_file_;
  VulkanRenderTargetCache& render_target_cache_;
  VkShaderStageFlags guest_shader_vertex_stages_;

  // Temporary storage for AnalyzeUcode calls on the processor thread.
  string::StringBuffer ucode_disasm_buffer_;
  // Reusable shader translator on the command processor thread.
  std::unique_ptr<SpirvShaderTranslator> shader_translator_;

  struct LayoutUID {
    size_t uid;
    size_t vector_span_offset;
    size_t vector_span_length;
  };
  std::mutex layouts_mutex_;
  // Texture binding layouts of different shaders, for obtaining layout UIDs.
  std::vector<VulkanShader::TextureBinding> texture_binding_layouts_;
  // Map of texture binding layouts used by shaders, for obtaining UIDs. Keys
  // are XXH3 hashes of layouts, values need manual collision resolution using
  // layout_vector_offset:layout_length of texture_binding_layouts_.
  std::unordered_multimap<uint64_t, LayoutUID, rex::IdentityHasher<uint64_t>>
      texture_binding_layout_map_;

  // Ucode hash -> shader.
  std::unordered_map<uint64_t, VulkanShader*, rex::IdentityHasher<uint64_t>> shaders_;
  // What was last loaded from a guest address: comparing the microcode is quicker than hashing it for every load.
  struct LoadedShader {
    uint32_t guest_address = 0;
    VulkanShader* shader = nullptr;
    std::vector<uint32_t> ucode;
  };
  std::array<LoadedShader, 1024> loaded_shaders_;

  // Geometry shaders for Xenos primitive types not supported by Vulkan.
  // Stores VK_NULL_HANDLE if failed to create.
  std::unordered_map<GeometryShaderKey, VkShaderModule, GeometryShaderKey::Hasher>
      geometry_shaders_;

  // Fixed-function emulation shaders for tessellation.
  bool tessellation_indexed_vertex_shader_attempted_ = false;
  VkShaderModule tessellation_indexed_vertex_shader_ = VK_NULL_HANDLE;
  bool tessellation_adaptive_vertex_shader_attempted_ = false;
  VkShaderModule tessellation_adaptive_vertex_shader_ = VK_NULL_HANDLE;
  std::unordered_map<TessellationControlShaderKey, VkShaderModule,
                     TessellationControlShaderKey::Hasher>
      tessellation_control_shaders_;

  // Empty depth-only pixel shader for writing to depth buffer using fragment
  // shader interlock when no Xenos pixel shader provided.
  VkShaderModule depth_only_fragment_shader_ = VK_NULL_HANDLE;
  VkShaderModule placeholder_pixel_shader_ = VK_NULL_HANDLE;
  // Depth-only shaders for float24 emulation when no Xenos pixel shader is
  // provided in host render target mode.
  VkShaderModule depth_float24_truncate_fragment_shader_ = VK_NULL_HANDLE;
  VkShaderModule depth_float24_round_fragment_shader_ = VK_NULL_HANDLE;

  std::unordered_map<PipelineDescription, Pipeline, PipelineDescription::Hasher> pipelines_;

  // Previously used pipeline, to avoid lookups if the state wasn't changed.
  const std::pair<const PipelineDescription, Pipeline>* last_pipeline_ = nullptr;
  // <Submission index, pipeline>.
  std::deque<std::pair<uint64_t, VkPipeline>> deferred_destroy_pipelines_;
  std::mutex deferred_destroy_lock_;

  // The driver's compiled pipelines, kept in the shader cache folder (vulkan_pipeline_cache_file):
  // read before the stored pipelines are built, written after if the build added any.
  void LoadDriverPipelineCache(const std::filesystem::path& path);
  void SaveDriverPipelineCache();
  VkPipelineCache driver_pipeline_cache_ = VK_NULL_HANDLE;
  std::filesystem::path driver_pipeline_cache_path_;
  size_t driver_pipeline_cache_saved_size_ = 0;

  // Currently open shader storage path.
  std::filesystem::path shader_storage_cache_root_;
  uint32_t shader_storage_title_id_ = 0;

  // Shader storage output stream, for preload in the next emulator runs.
  FILE* shader_storage_file_ = nullptr;
  // For only writing shaders to the currently open storage once, incremented
  // when switching the storage.
  uint32_t shader_storage_index_ = 0;
  bool shader_storage_file_flush_needed_ = false;

  // Pipeline storage output stream, for preload in the next emulator runs.
  FILE* pipeline_storage_file_ = nullptr;
  bool pipeline_storage_file_flush_needed_ = false;

  // Thread for asynchronous writing to the storage streams.
  void StorageWriteThread();
  std::mutex storage_write_request_lock_;
  std::condition_variable storage_write_request_cond_;
  // Storage thread input is protected with storage_write_request_lock_, and the
  // thread is notified about its change via storage_write_request_cond_.
  std::deque<const Shader*> storage_write_shader_queue_;
  std::deque<PipelineStoredDescription> storage_write_pipeline_queue_;
  bool storage_write_flush_shaders_ = false;
  bool storage_write_flush_pipelines_ = false;
  bool storage_write_thread_shutdown_ = false;
  std::unique_ptr<rex::thread::Thread> storage_write_thread_;

  mutable std::mutex creation_request_lock_;
  std::condition_variable creation_request_cond_;
  std::priority_queue<PipelineCreationArguments, std::vector<PipelineCreationArguments>,
                      PipelineCreationArgumentsPriorityComparator>
      creation_queue_;
  size_t creation_threads_busy_ = 0;
  // Pipelines built ahead of their first draw (PrepareGuestShader): taken by creation threads 1+
  // when creation_queue_ is empty, not awaited at submission end. Under creation_request_lock_.
  std::deque<PipelineCreationArguments> early_creation_queue_;

  // PrepareGuestShader input, under prepare_lock_.
  std::mutex prepare_lock_;
  std::vector<std::pair<xenos::ShaderType, std::vector<uint32_t>>> prepare_queue_;
  std::atomic<bool> prepare_pending_{false};
  // Stored pipeline descriptions whose shaders were not loaded yet (processor thread).
  std::vector<PipelineStoredDescription> waiting_pipelines_;
  bool waiting_pipelines_changed_ = false;
  size_t prepared_shader_count_ = 0;
  size_t prepared_pipeline_count_ = 0;
  // Processor thread, from EndSubmission: loads prepared shaders and queues the pipelines that
  // have all their shaders now, within a time budget.
  void ProcessPreparedShaders();
  // Processor thread: a draw needs a pipeline still in the early queue or being built early.
  void FinishEarlyPipeline(std::pair<const PipelineDescription, Pipeline>& pipeline);
  bool startup_loading_ = false;
  std::unique_ptr<rex::thread::Event> creation_completion_event_;
  bool creation_completion_set_event_ = false;
  size_t creation_threads_shutdown_from_ = SIZE_MAX;
  std::vector<std::unique_ptr<rex::thread::Thread>> creation_threads_;
};

}  // namespace rex::graphics::vulkan
