/**
 * vulkan_offline_pipelines: guest graphics pipelines that depend only on the shaders.
 *
 * Stock Xenia/ReXGlue bakes the render state of each draw into its Vulkan pipeline (blend, depth,
 * stencil, culling, primitive type, render target formats), so a pipeline can only be built once
 * the game has drawn with that combination. Here:
 * - render state is dynamic (VK_EXT_extended_dynamic_state 1 and 2, core in Vulkan 1.3, and the
 *   parts of VK_EXT_extended_dynamic_state3 the device has: polygon mode, depth clamp, sample
 *   count and mask, blending and write masks);
 * - each pipeline is fast-linked from four graphics pipeline libraries
 *   (VK_EXT_graphics_pipeline_library): vertex input (primitive class), pre-rasterization (the
 *   vertex shader, plus the geometry shader the SDK adds for rectangle / point / quad lists),
 *   fragment shader (the pixel shader) and fragment output (render target formats);
 * - shader translations don't depend on the other shader of the pair (the vertex shader passes on
 *   every interpolator it writes, the pixel shader reads every one it may need and zeroes those the
 *   vertex shader of the draw doesn't write, from a system constant);
 * - at start, the libraries of every stored shader (the .xsh storage, which the game port fills
 *   from the game's files) are made on several threads, so play only links them.
 * Any state still baked in on a device without the matching dynamic state goes into the library
 * key. The stock path is unchanged with the option off.
 */

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/thread.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/vulkan/command_processor.h>
#include <rex/graphics/vulkan/pipeline_cache.h>
#include <rex/graphics/vulkan/shader.h>
#include <rex/graphics/xenos.h>
#include <rex/hash.h>
#include <rex/memory.h>


REXCVAR_DEFINE_BOOL(vulkan_offline_pipelines, false, "GPU/Vulkan",
                    "Guest pipelines depend only on the shaders: render state is dynamic "
                    "(extended dynamic state 1-3), pipelines are fast-linked from per-shader "
                    "pipeline libraries made for every stored shader at start. Needs Vulkan 1.3 "
                    "and VK_EXT_graphics_pipeline_library; off = stock pipelines")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(vulkan_offline_lto, -1, "GPU/Vulkan",
                     "vulkan_offline_pipelines: link with link-time optimisation (a real compile) "
                     "-1 = only where a driver needs it (AMD proprietary: depth-only draws whose "
                     "pixel shader can discard, which fast links get wrong), 0 = never, "
                     "1 = always")
    .range(-1, 1)
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_geometry_variants, true, "GPU/Vulkan",
                    "vulkan_offline_pipelines: at start, also make every vertex shader's "
                    "libraries for rectangle, point and quad lists (the geometry shaders the "
                    "SDK adds for them)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_param_gen_variants, false, "GPU/Vulkan",
                    "vulkan_offline_pipelines: at start, also make every pixel shader's library "
                    "without the per-draw pixel parameters and input count (draws that need neither "
                    "take it: less GPU time, twice the pixel shader libraries)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(vulkan_offline_centroid_variants, true, "GPU/Vulkan",
                    "vulkan_offline_pipelines: at start, also make every pixel shader's library "
                    "with all inputs sampled at the centroid (multisampled draws)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_STRING(vulkan_offline_centroid_patterns, "", "GPU/Vulkan",
                      "vulkan_offline_pipelines: per-interpolator centroid patterns a game sets "
                      "(SQ_INTERPOLATOR_CNTL sampling_pattern, \"centers and centroids\"), as a "
                      "comma list of hex masks of the interpolators sampled at the CENTER (e.g. "
                      "\"F,3F,7F\": interpolators 0-3, 0-5, 0-6 at the center, the rest at the "
                      "centroid). At start every pixel shader also gets a library for each. Empty = "
                      "only none / all at the centroid")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_stored_centroid_masks, true, "GPU/Vulkan",
                    "vulkan_offline_pipelines: at start, also make each pixel shader's library with "
                    "the \"centers and centroids\" pattern its stored pipelines (the shader "
                    "storage, or a port's recipe) were drawn with")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_vertex_fetch, true, "GPU/Vulkan",
                    "vulkan_offline_pipelines: translate vertex shaders with their vertex fetch "
                    "fields cleared and read the real fields per draw (format, stride, offset, "
                    "destination...), so one translation serves every vertex layout a game "
                    "rewrites its vertex shaders for; off = a translation per rewritten shader")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(vulkan_offline_vertex_fetch_baked, false, "GPU/Vulkan",
                    "vulkan_offline_vertex_fetch: a vertex shader whose own libraries (its vertex "
                    "layout in the translation) are ready draws with them; the shared translation "
                    "with the per-draw vertex fetch only covers the others until the background "
                    "has made theirs. Stored shaders get theirs at start, game-made ones in the "
                    "background")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(vulkan_offline_dynamic_state3, -1, "GPU/Vulkan",
                     "vulkan_offline_pipelines: extended dynamic state 3 groups used where the "
                     "device has them (bits: 1 polygon mode, 2 depth clamp, 4 samples, 8 sample "
                     "mask, 16 blending); a group left out is part of the pipeline libraries' "
                     "keys (more libraries, prepared at start). -1 = all")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_lto_background, false, "GPU/Vulkan",
                    "vulkan_offline_pipelines: a pipeline that needs link-time optimisation "
                    "(vulkan_offline_lto) is fast-linked at the draw and optimised on a background "
                    "thread, then swapped in (no 100-250 ms compile at the draw; until the swap a "
                    "driver that needs the optimisation may draw it wrong, e.g. AMD's missing "
                    "discard). Off = the optimised link at the draw")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(vulkan_offline_background, true, "GPU/Vulkan",
                    "vulkan_offline_pipelines: make the pipeline libraries of the shaders a game "
                    "creates while running on a background thread (a draw that needs one waits "
                    "for it); off = on the GPU thread when the shader is given")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);
REXCVAR_DEFINE_BOOL(vulkan_offline_draw_needed_only, false, "GPU/Vulkan",
                    "vulkan_offline_background: a draw that needs a game-made shader the background "
                    "hasn't reached yet makes only the libraries it uses (the rest as later draws "
                    "use them), not every predicted one on the GPU thread")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);
REXCVAR_DEFINE_BOOL(vulkan_offline_background_vertex_first, false, "GPU/Vulkan",
                    "vulkan_offline_background: game-made vertex shaders go before the queued pixel "
                    "shaders (a few cheap libraries each, and every draw needs one), instead of in the "
                    "order the game made them")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(vulkan_offline_log, false, "GPU/Vulkan",
                    "vulkan_offline_pipelines: log every link and every library made while "
                    "playing")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DECLARE(std::string, shader_build_progress_file);
REXCVAR_DECLARE(int32_t, vulkan_pipeline_creation_threads);
REXCVAR_DECLARE(bool, vulkan_dynamic_rendering);

namespace rex::graphics::vulkan {

namespace {

// The topology the vertex input library is made with: one per Vulkan topology class, as the
// dynamic topology may only change within its class on devices without
// dynamicPrimitiveTopologyUnrestricted.
uint32_t GetOfflineTopologyClass(uint32_t topology) {
  // PipelinePrimitiveTopology: 0 point list, 1 line list, 2 line strip, 3 triangle list,
  // 4 triangle strip, 5 triangle fan, 6 line list with adjacency, 7 patch list.
  switch (topology) {
    case 0:
      return 0;
    case 1:
    case 2:
    case 6:
      return 1;
    case 7:
      return 7;
    default:
      return 3;
  }
}

VkPrimitiveTopology GetVkTopology(uint32_t topology) {
  static const VkPrimitiveTopology kMap[] = {
      VK_PRIMITIVE_TOPOLOGY_POINT_LIST,     VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
      VK_PRIMITIVE_TOPOLOGY_LINE_STRIP,     VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
      VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN,
      VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY, VK_PRIMITIVE_TOPOLOGY_PATCH_LIST,
  };
  return kMap[topology & 7];
}

uint64_t ElapsedUs(std::chrono::steady_clock::time_point start) {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
}

void AtomicMax(std::atomic<uint64_t>& target, uint64_t value) {
  uint64_t current = target.load(std::memory_order_relaxed);
  while (value > current &&
         !target.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
  }
}

}  // namespace

void VulkanPipelineCache::AppendOfflineDynamicStates(VkDynamicState* states,
                                                     uint32_t& count) const {
  // Core in Vulkan 1.3 (VK_EXT_extended_dynamic_state, VK_EXT_extended_dynamic_state2).
  states[count++] = VK_DYNAMIC_STATE_CULL_MODE;
  states[count++] = VK_DYNAMIC_STATE_FRONT_FACE;
  states[count++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
  states[count++] = VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_DEPTH_COMPARE_OP;
  states[count++] = VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_STENCIL_OP;
  states[count++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE;
  states[count++] = VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE;
  // With the fragment shader interlock, the depth and stencil tests and depth bias stay disabled
  // (done in the shader), so their values, static there, are never needed.
  // VK_EXT_extended_dynamic_state3, where the device has it.
  if (offline_dynamic_polygon_mode_) {
    states[count++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
  }
  if (offline_dynamic_depth_clamp_) {
    states[count++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
  }
  if (offline_dynamic_samples_) {
    states[count++] = VK_DYNAMIC_STATE_RASTERIZATION_SAMPLES_EXT;
  }
  if (offline_dynamic_sample_mask_) {
    states[count++] = VK_DYNAMIC_STATE_SAMPLE_MASK_EXT;
  }
  if (offline_dynamic_blend_) {
    states[count++] = VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT;
    states[count++] = VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT;
    states[count++] = VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT;
  }
}

void VulkanPipelineCache::StripOfflineDescription(PipelineDescription& description) const {
  description.primitive_topology =
      PipelinePrimitiveTopology(GetOfflineTopologyClass(uint32_t(description.primitive_topology)));
  description.primitive_restart = 0;
  description.cull_front = 0;
  description.cull_back = 0;
  description.front_face_clockwise = 0;
  description.rasterizer_discard = 0;
  description.depth_write_enable = 0;
  description.depth_compare_op = xenos::CompareFunction(0);
  description.stencil_test_enable = 0;
  description.stencil_front_fail_op = xenos::StencilOp(0);
  description.stencil_front_pass_op = xenos::StencilOp(0);
  description.stencil_front_depth_fail_op = xenos::StencilOp(0);
  description.stencil_front_compare_op = xenos::CompareFunction(0);
  description.stencil_back_fail_op = xenos::StencilOp(0);
  description.stencil_back_pass_op = xenos::StencilOp(0);
  description.stencil_back_depth_fail_op = xenos::StencilOp(0);
  description.stencil_back_compare_op = xenos::CompareFunction(0);
  if (offline_dynamic_polygon_mode_) {
    description.polygon_mode = PipelinePolygonMode::kFill;
  }
  if (offline_dynamic_depth_clamp_) {
    description.depth_clamp_enable = 0;
  }
  if (offline_dynamic_blend_) {
    std::memset(description.render_targets, 0, sizeof(description.render_targets));
  }
  if (offline_dynamic_samples_) {
    // Only the attachment formats stay (the fragment output library); the sample count of the
    // attachments is in the key still, as the formats of a pass come with it.
  }
}

void VulkanPipelineCache::FillOfflineDynamicState(const PipelineDescription& d) {
  OfflineDynamicState& s = offline_dynamic_state_;
  const bool fsi =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  s.cull_mode = VK_CULL_MODE_NONE;
  if (d.cull_front) {
    s.cull_mode |= VK_CULL_MODE_FRONT_BIT;
  }
  if (d.cull_back) {
    s.cull_mode |= VK_CULL_MODE_BACK_BIT;
  }
  s.front_face = d.front_face_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  s.primitive_topology = GetVkTopology(uint32_t(d.primitive_topology));
  s.primitive_restart = d.primitive_restart ? VK_TRUE : VK_FALSE;
  s.rasterizer_discard = d.rasterizer_discard ? VK_TRUE : VK_FALSE;
  const bool depth_attachment = !fsi && (d.render_pass_key.depth_and_color_used & 0b1);
  s.depth_bias_enable = depth_attachment ? VK_TRUE : VK_FALSE;
  s.depth_test = VK_FALSE;
  s.depth_write = VK_FALSE;
  s.depth_compare = VK_COMPARE_OP_ALWAYS;
  s.stencil_test = VK_FALSE;
  std::memset(s.stencil_ops, 0, sizeof(s.stencil_ops));
  if (!fsi) {
    if (d.depth_write_enable || d.depth_compare_op != xenos::CompareFunction::kAlways) {
      s.depth_test = VK_TRUE;
      s.depth_write = d.depth_write_enable ? VK_TRUE : VK_FALSE;
      s.depth_compare = VkCompareOp(uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(d.depth_compare_op));
    }
    if (d.stencil_test_enable) {
      s.stencil_test = VK_TRUE;
      s.stencil_ops[0][0] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_front_fail_op);
      s.stencil_ops[0][1] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_front_pass_op);
      s.stencil_ops[0][2] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_front_depth_fail_op);
      s.stencil_ops[0][3] = uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(d.stencil_front_compare_op);
      s.stencil_ops[1][0] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_back_fail_op);
      s.stencil_ops[1][1] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_back_pass_op);
      s.stencil_ops[1][2] = uint32_t(VK_STENCIL_OP_KEEP) + uint32_t(d.stencil_back_depth_fail_op);
      s.stencil_ops[1][3] = uint32_t(VK_COMPARE_OP_NEVER) + uint32_t(d.stencil_back_compare_op);
    }
  }
  switch (d.polygon_mode) {
    case PipelinePolygonMode::kLine:
      s.polygon_mode = VK_POLYGON_MODE_LINE;
      break;
    case PipelinePolygonMode::kPoint:
      s.polygon_mode = VK_POLYGON_MODE_POINT;
      break;
    default:
      s.polygon_mode = VK_POLYGON_MODE_FILL;
      break;
  }
  s.depth_clamp = d.depth_clamp_enable ? VK_TRUE : VK_FALSE;

  // Multisampling, as BuildPipelineCreateState.
  const bool subpass_has_attachments = !fsi && d.render_pass_key.depth_and_color_used != 0;
  s.sample_mask = UINT32_MAX;
  if (d.rasterizer_discard || (!fsi && !subpass_has_attachments)) {
    s.rasterization_samples = VK_SAMPLE_COUNT_1_BIT;
  } else if (d.render_pass_key.msaa_samples == xenos::MsaaSamples::k2X &&
             !render_target_cache_.IsMsaa2xSupported(subpass_has_attachments)) {
    s.rasterization_samples = VK_SAMPLE_COUNT_4_BIT;
    if (subpass_has_attachments) {
      s.sample_mask = 0b1001;
    }
  } else {
    s.rasterization_samples =
        VkSampleCountFlagBits(uint32_t(1) << uint32_t(d.render_pass_key.msaa_samples));
  }

  // Blending, as BuildPipelineCreateState.
  static const VkBlendFactor kBlendFactorMap[] = {
      VK_BLEND_FACTOR_ZERO,           VK_BLEND_FACTOR_ONE,
      VK_BLEND_FACTOR_SRC_COLOR,      VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
      VK_BLEND_FACTOR_DST_COLOR,      VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
      VK_BLEND_FACTOR_SRC_ALPHA,      VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      VK_BLEND_FACTOR_DST_ALPHA,      VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
      VK_BLEND_FACTOR_CONSTANT_COLOR, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
      VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
      VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_ZERO,
  };
  static const VkBlendOp kBlendOpMap[] = {
      VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX,
      VK_BLEND_OP_REVERSE_SUBTRACT, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD, VK_BLEND_OP_ADD};
  uint32_t color_rts_used = fsi ? 0 : (d.render_pass_key.depth_and_color_used >> 1);
  s.color_attachment_count = 32 - rex::lzcnt(color_rts_used);
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    s.blend_enable[i] = VK_FALSE;
    s.blend_equation[i] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                           VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
    s.color_write_mask[i] = 0;
    if (!(color_rts_used & (uint32_t(1) << i))) {
      continue;
    }
    const PipelineRenderTarget& rt = d.render_targets[i];
    if (rt.src_color_blend_factor != PipelineBlendFactor::kOne ||
        rt.dst_color_blend_factor != PipelineBlendFactor::kZero ||
        rt.color_blend_op != xenos::BlendOp::kAdd ||
        rt.src_alpha_blend_factor != PipelineBlendFactor::kOne ||
        rt.dst_alpha_blend_factor != PipelineBlendFactor::kZero ||
        rt.alpha_blend_op != xenos::BlendOp::kAdd) {
      s.blend_enable[i] = VK_TRUE;
      s.blend_equation[i].srcColorBlendFactor = kBlendFactorMap[uint32_t(rt.src_color_blend_factor)];
      s.blend_equation[i].dstColorBlendFactor = kBlendFactorMap[uint32_t(rt.dst_color_blend_factor)];
      s.blend_equation[i].colorBlendOp = kBlendOpMap[uint32_t(rt.color_blend_op)];
      s.blend_equation[i].srcAlphaBlendFactor = kBlendFactorMap[uint32_t(rt.src_alpha_blend_factor)];
      s.blend_equation[i].dstAlphaBlendFactor = kBlendFactorMap[uint32_t(rt.dst_alpha_blend_factor)];
      s.blend_equation[i].alphaBlendOp = kBlendOpMap[uint32_t(rt.alpha_blend_op)];
    }
    s.color_write_mask[i] = VkColorComponentFlags(rt.color_write_mask);
  }
}

VulkanPipelineCache::PipelineDescription VulkanPipelineCache::GetOfflineLibraryKey(
    OfflineLibraryType type, const PipelineDescription& d) const {
  PipelineDescription key;
  switch (type) {
    case OfflineLibraryType::kVertexInput:
      key.primitive_topology =
          PipelinePrimitiveTopology(GetOfflineTopologyClass(uint32_t(d.primitive_topology)));
      break;
    case OfflineLibraryType::kPreRasterization:
      key.vertex_shader_hash = d.vertex_shader_hash;
      key.vertex_shader_modification = d.vertex_shader_modification;
      key.geometry_shader = d.geometry_shader;
      key.tessellation_mode = d.tessellation_mode;
      // The topology is vertex input state (and dynamic); only patch lists change the stages.
      if (d.primitive_topology == PipelinePrimitiveTopology::kPatchList) {
        key.primitive_topology = PipelinePrimitiveTopology::kPatchList;
      }
      if (!offline_dynamic_polygon_mode_) {
        key.polygon_mode = d.polygon_mode;
      }
      if (!offline_dynamic_depth_clamp_) {
        key.depth_clamp_enable = d.depth_clamp_enable;
      }
      break;
    case OfflineLibraryType::kFragmentShader:
    case OfflineLibraryType::kFragmentOutput: {
      if (type == OfflineLibraryType::kFragmentShader) {
        key.pixel_shader_hash = d.pixel_shader_hash;
        key.pixel_shader_modification = d.pixel_shader_hash ? d.pixel_shader_modification : 0;
      } else {
        key.render_pass_key = d.render_pass_key;
        if (!offline_dynamic_blend_) {
          std::memcpy(key.render_targets, d.render_targets, sizeof(key.render_targets));
        }
      }
      key.sample_rate_shading = d.sample_rate_shading;
      // The multisample state must be the same in both libraries of a link: with a dynamic sample
      // count (and mask) it's fixed, otherwise it's in both keys.
      if (!offline_dynamic_samples_ || !offline_dynamic_sample_mask_) {
        const bool fsi =
            render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
        const bool has_attachments = !fsi && d.render_pass_key.depth_and_color_used != 0;
        // Encoded in fields the key doesn't otherwise use for these library types.
        key.vertex_shader_modification =
            (uint64_t(1) << 63) | (uint64_t(d.render_pass_key.msaa_samples) << 1) |
            uint64_t(has_attachments);
      }
      break;
    }
    default:
      break;
  }
  return key;
}

VkPipelineLayout VulkanPipelineCache::GetOfflineLibraryLayout(bool is_vertex, size_t texture_count,
                                                              size_t sampler_count) {
  std::lock_guard<std::recursive_mutex> lock(offline_shared_caches_mutex_);
  uint64_t key = (uint64_t(is_vertex) << 63) | (uint64_t(texture_count) << 32) | sampler_count;
  auto it = offline_library_layouts_.find(key);
  if (it != offline_library_layouts_.end()) {
    return it->second;
  }
  VkPipelineLayout layout =
      command_processor_.CreateOfflineLibraryPipelineLayout(is_vertex, texture_count, sampler_count);
  offline_library_layouts_.emplace(key, layout);
  return layout;
}

VkPipeline VulkanPipelineCache::GetOrCreateOfflineLibrary(
    OfflineLibraryType type, const PipelineDescription& full_description,
    const PipelineCreationArguments& creation_arguments, bool during_play) {
  PipelineDescription key = GetOfflineLibraryKey(type, full_description);
  OfflineLibrary* library;
  {
    std::lock_guard<std::mutex> lock(offline_libraries_mutex_);
    auto& map = offline_libraries_[size_t(type)];
    auto it = map.find(key);
    if (it == map.end()) {
      it = map.emplace(key, std::make_unique<OfflineLibrary>()).first;
    }
    library = it->second.get();
  }
  std::call_once(library->once, [&]() {
    const auto start = std::chrono::steady_clock::now();
    PipelineCreateState st;
    if (!BuildPipelineCreateState(full_description, creation_arguments, VK_NULL_HANDLE, st)) {
      REXGPU_ERROR("[offline] Failed to set up a {} library (vs {:016X}, ps {:016X})",
                   uint32_t(type), full_description.vertex_shader_hash,
                   full_description.pixel_shader_hash);
      return;
    }
    VkGraphicsPipelineCreateInfo& ci = st.pipeline_create_info;
    VkGraphicsPipelineLibraryCreateInfoEXT library_info = {
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    // Only the fragment output library has the attachment formats.
    VkPipelineRenderingCreateInfo rendering_info_no_attachments = {
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    library_info.pNext = &rendering_info_no_attachments;
    ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR |
               VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
    ci.pNext = &library_info;
    ci.renderPass = VK_NULL_HANDLE;
    ci.layout = VK_NULL_HANDLE;
    // The multisample state must match between the fragment shader and output libraries.
    if (offline_dynamic_samples_) {
      st.multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    }
    if (offline_dynamic_sample_mask_) {
      st.multisample_state.pSampleMask = nullptr;
    }
    const VulkanShader::VulkanTranslation* vs = creation_arguments.vertex_shader;
    const VulkanShader::VulkanTranslation* ps = creation_arguments.pixel_shader;
    switch (type) {
      case OfflineLibraryType::kVertexInput:
        library_info.flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT;
        ci.stageCount = 0;
        ci.pStages = nullptr;
        break;
      case OfflineLibraryType::kPreRasterization: {
        library_info.flags = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT;
        // Every stage but the fragment one (it's last when present).
        uint32_t stage_count = st.shader_stage_count;
        if (stage_count &&
            st.shader_stages[stage_count - 1].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
          --stage_count;
        }
        ci.stageCount = stage_count;
        const VulkanShader& vertex_shader = static_cast<const VulkanShader&>(vs->shader());
        ci.layout = GetOfflineLibraryLayout(
            true, vertex_shader.GetTextureBindingsAfterTranslation().size(),
            vertex_shader.GetSamplerBindingsAfterTranslation().size());
        break;
      }
      case OfflineLibraryType::kFragmentShader: {
        library_info.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
        uint32_t stage_count = st.shader_stage_count;
        if (stage_count &&
            st.shader_stages[stage_count - 1].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
          ci.pStages = &st.shader_stages[stage_count - 1];
          ci.stageCount = 1;
        } else {
          ci.pStages = nullptr;
          ci.stageCount = 0;
        }
        size_t texture_count = 0, sampler_count = 0;
        if (ps) {
          const VulkanShader& pixel_shader = static_cast<const VulkanShader&>(ps->shader());
          texture_count = pixel_shader.GetTextureBindingsAfterTranslation().size();
          sampler_count = pixel_shader.GetSamplerBindingsAfterTranslation().size();
        }
        ci.layout = GetOfflineLibraryLayout(false, texture_count, sampler_count);
        break;
      }
      case OfflineLibraryType::kFragmentOutput:
        library_info.flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
        ci.stageCount = 0;
        ci.pStages = nullptr;
        library_info.pNext = &st.pipeline_rendering_create_info;
        st.pipeline_rendering_create_info.pNext = nullptr;
        break;
      default:
        return;
    }
    const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkResult result = vulkan_device->functions().vkCreateGraphicsPipelines(
        vulkan_device->device(), driver_pipeline_cache_, 1, &ci, nullptr, &pipeline);
    if (result != VK_SUCCESS) {
      REXGPU_ERROR("[offline] vkCreateGraphicsPipelines failed for a {} library: {} (vs {:016X}, "
                   "ps {:016X})",
                   uint32_t(type), int32_t(result), full_description.vertex_shader_hash,
                   full_description.pixel_shader_hash);
      return;
    }
    library->pipeline = pipeline;
    uint64_t us = ElapsedUs(start);
    if (during_play) {
      offline_stats_.runtime_libraries.fetch_add(1, std::memory_order_relaxed);
      offline_stats_.runtime_library_us.fetch_add(us, std::memory_order_relaxed);
      if (type == OfflineLibraryType::kPreRasterization ||
          (type == OfflineLibraryType::kFragmentShader && ci.stageCount)) {
        // A shader compile while playing: counted with the pipelines built during play.
        VulkanCommandProcessor::frame_work_.pipelines_created.fetch_add(1,
                                                                        std::memory_order_relaxed);
      }
      // Fragment output and vertex input libraries have no shader: listed apart, they are cheap.
      static const char* const kTypeNames[] = {"vertex input", "pre-rasterization",
                                               "fragment shader", "fragment output"};
      REXGPU_INFO("[offline] {} library made while playing in {:.2f} ms (vs {:016X}/{:016X}, "
                  "ps {:016X}/{:016X}, gs {}, rpk {:08X})",
                  kTypeNames[size_t(type)], us / 1000.0, full_description.vertex_shader_hash,
                  full_description.vertex_shader_modification, full_description.pixel_shader_hash,
                  full_description.pixel_shader_modification,
                  uint32_t(full_description.geometry_shader), full_description.render_pass_key.key);
      // What this shader had (prepared or made before), to tell a variant the prediction missed
      // from a shader it never reached.
      if (type == OfflineLibraryType::kPreRasterization ||
          type == OfflineLibraryType::kFragmentShader) {
        const bool vertex = type == OfflineLibraryType::kPreRasterization;
        const uint64_t hash = vertex ? key.vertex_shader_hash : key.pixel_shader_hash;
        std::string others;
        uint32_t other_count = 0;
        {
          std::lock_guard<std::mutex> lock(offline_libraries_mutex_);
          for (const auto& entry : offline_libraries_[size_t(type)]) {
            const PipelineDescription& other = entry.first;
            if ((vertex ? other.vertex_shader_hash : other.pixel_shader_hash) != hash ||
                entry.second.get() == library) {
              continue;
            }
            if (++other_count <= 24) {
              others += vertex ? fmt::format(" {:016X}/gs{}", other.vertex_shader_modification,
                                             uint32_t(other.geometry_shader))
                               : fmt::format(" {:016X}{}", other.pixel_shader_modification,
                                             other.sample_rate_shading ? "/ssr" : "");
            }
          }
        }
        REXGPU_INFO("[offline]   this shader's other {} libraries ({}):{}",
                    vertex ? "pre-rasterization" : "fragment shader", other_count,
                    other_count ? others : std::string(" none"));
      }
    } else {
      offline_stats_.prepared_libraries.fetch_add(1, std::memory_order_relaxed);
      if (REXCVAR_GET(vulkan_offline_log)) {
        REXGPU_INFO("[offline] prepared library {} (vs {:016X}/{:016X}, ps {:016X}/{:016X}, gs {})",
                    uint32_t(type), full_description.vertex_shader_hash,
                    full_description.vertex_shader_modification,
                    full_description.pixel_shader_hash, full_description.pixel_shader_modification,
                    uint32_t(full_description.geometry_shader));
      }
    }
  });
  return library->pipeline;
}

bool VulkanPipelineCache::LinkOfflinePipeline(
    const PipelineDescription& full_description,
    std::pair<const PipelineDescription, Pipeline>& pipeline) {
  PipelineCreationArguments creation_arguments;
  if (!TryGetPipelineCreationArgumentsForDescription(full_description, &pipeline,
                                                     creation_arguments)) {
    return false;
  }
  VkPipeline libraries[size_t(OfflineLibraryType::kCount)];
  for (size_t i = 0; i < size_t(OfflineLibraryType::kCount); ++i) {
    libraries[i] = GetOrCreateOfflineLibrary(OfflineLibraryType(i), full_description,
                                             creation_arguments, true);
    if (libraries[i] == VK_NULL_HANDLE) {
      return false;
    }
  }

  bool lto = false;
  int32_t lto_mode = REXCVAR_GET(vulkan_offline_lto);
  if (lto_mode > 0) {
    lto = true;
  } else if (lto_mode < 0 && offline_amd_lto_ && creation_arguments.pixel_shader &&
             !(full_description.render_pass_key.depth_and_color_used >> 1)) {
    // AMD's fast link drops the discard of a depth-only pipeline (Super Odyssey's black squares,
    // 2026-11-27). The alpha test is a discard too, in any shader writing color 0.
    const Shader& pixel_shader = creation_arguments.pixel_shader->shader();
    lto = pixel_shader.kills_pixels() || pixel_shader.writes_color_target(0);
  }

  // vulkan_offline_lto_background: the fast link now, the optimised one on a background thread.
  bool lto_later = false;
  if (lto && offline_lto_background_) {
    lto = false;
    lto_later = true;
  }

  VkPipelineLibraryCreateInfoKHR library_info = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
  library_info.libraryCount = uint32_t(size_t(OfflineLibraryType::kCount));
  library_info.pLibraries = libraries;
  VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &library_info;
  ci.flags = lto ? VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT : 0;
  ci.layout = creation_arguments.pipeline_layout->GetPipelineLayout();
  ci.basePipelineIndex = -1;
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const auto start = std::chrono::steady_clock::now();
  VkPipeline linked = VK_NULL_HANDLE;
  VkResult result = vulkan_device->functions().vkCreateGraphicsPipelines(
      vulkan_device->device(), driver_pipeline_cache_, 1, &ci, nullptr, &linked);
  uint64_t us = ElapsedUs(start);
  if (result != VK_SUCCESS) {
    REXGPU_ERROR("[offline] Link failed: {} (vs {:016X}, ps {:016X})", int32_t(result),
                 full_description.vertex_shader_hash, full_description.pixel_shader_hash);
    return false;
  }
  if (lto) {
    offline_stats_.optimized_links.fetch_add(1, std::memory_order_relaxed);
    offline_stats_.optimized_link_us.fetch_add(us, std::memory_order_relaxed);
    // An optimized link is a compile: counted with the pipelines built during play.
    VulkanCommandProcessor::frame_work_.pipelines_created.fetch_add(1, std::memory_order_relaxed);
  } else {
    offline_stats_.links.fetch_add(1, std::memory_order_relaxed);
    offline_stats_.link_us.fetch_add(us, std::memory_order_relaxed);
    AtomicMax(offline_stats_.link_max_us, us);
  }
  if (REXCVAR_GET(vulkan_offline_log) || us >= 5000) {
    REXGPU_INFO("[offline] {} link {:.3f} ms (vs {:016X}, ps {:016X}, rpk {:08X})",
                lto ? "optimized" : "fast", us / 1000.0, full_description.vertex_shader_hash,
                full_description.pixel_shader_hash, full_description.render_pass_key.key);
  }
  pipeline.second.pipeline.store(linked, std::memory_order_release);
  pipeline.second.pipeline_layout.store(creation_arguments.pipeline_layout,
                                        std::memory_order_release);
  pipeline.second.is_placeholder.store(false, std::memory_order_release);
  if (lto_later) {
    OfflineOptimizedLink link;
    link.pipeline = &pipeline.second;
    std::memcpy(link.libraries, libraries, sizeof(libraries));
    link.layout = ci.layout;
    link.vertex_shader_hash = full_description.vertex_shader_hash;
    link.pixel_shader_hash = full_description.pixel_shader_hash;
    link.render_pass_key = full_description.render_pass_key.key;
    link.linked = VK_NULL_HANDLE;
    {
      std::lock_guard<std::mutex> lock(offline_background_mutex_);
      offline_optimized_link_queue_.push_back(link);
      StartOfflineBackgroundThreadsLocked();
    }
    offline_background_cond_.notify_all();
  }
  return true;
}

void VulkanPipelineCache::MakeOfflineOptimizedLink(OfflineOptimizedLink& link) {
  VkPipelineLibraryCreateInfoKHR library_info = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
  library_info.libraryCount = uint32_t(size_t(OfflineLibraryType::kCount));
  library_info.pLibraries = link.libraries;
  VkGraphicsPipelineCreateInfo ci = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  ci.pNext = &library_info;
  ci.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
  ci.layout = link.layout;
  ci.basePipelineIndex = -1;
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const auto start = std::chrono::steady_clock::now();
  VkResult result = vulkan_device->functions().vkCreateGraphicsPipelines(
      vulkan_device->device(), driver_pipeline_cache_, 1, &ci, nullptr, &link.linked);
  uint64_t us = ElapsedUs(start);
  if (result != VK_SUCCESS) {
    // The fast link stays.
    link.linked = VK_NULL_HANDLE;
    REXGPU_ERROR("[offline] Background optimized link failed: {} (vs {:016X}, ps {:016X})",
                 int32_t(result), link.vertex_shader_hash, link.pixel_shader_hash);
    return;
  }
  offline_stats_.background_optimized_links.fetch_add(1, std::memory_order_relaxed);
  offline_stats_.background_optimized_link_us.fetch_add(us, std::memory_order_relaxed);
  REXGPU_INFO("[offline] optimized link {:.3f} ms (background; vs {:016X}, ps {:016X}, rpk {:08X})",
              us / 1000.0, link.vertex_shader_hash, link.pixel_shader_hash, link.render_pass_key);
}

void VulkanPipelineCache::SwapInOfflineOptimizedLinks() {
  if (!offline_optimized_links_done_pending_.load(std::memory_order_acquire)) {
    return;
  }
  std::vector<OfflineOptimizedLink> done;
  {
    std::lock_guard<std::mutex> lock(offline_background_mutex_);
    done.swap(offline_optimized_links_done_);
    offline_optimized_links_done_pending_.store(false, std::memory_order_relaxed);
  }
  const uint64_t submission = command_processor_.GetCurrentSubmission();
  std::lock_guard<std::mutex> lock(deferred_destroy_lock_);
  for (const OfflineOptimizedLink& link : done) {
    VkPipeline fast = link.pipeline->pipeline.exchange(link.linked, std::memory_order_acq_rel);
    if (fast != VK_NULL_HANDLE) {
      // Possibly bound in the submission being recorded.
      deferred_destroy_pipelines_.emplace_back(submission, fast);
    }
  }
}

bool VulkanPipelineCache::ConfigureOfflinePipeline(
    VulkanShader::VulkanTranslation* vertex_shader, VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, VkPipeline& pipeline_out,
    const PipelineLayoutProvider*& pipeline_layout_out, void** pipeline_handle_out) {
  SwapInOfflineOptimizedLinks();
  PipelineDescription full_description;
  if (!GetCurrentStateDescription(vertex_shader, pixel_shader, primitive_processing_result,
                                  normalized_depth_control, normalized_color_mask, render_pass_key,
                                  full_description)) {
    return false;
  }
  FillOfflineDynamicState(full_description);
  PipelineDescription description = full_description;
  StripOfflineDescription(description);
  if (last_pipeline_ && last_pipeline_->first == description) {
    VkPipeline last_pipeline = last_pipeline_->second.pipeline.load(std::memory_order_acquire);
    const PipelineLayoutProvider* last_layout =
        last_pipeline_->second.pipeline_layout.load(std::memory_order_acquire);
    if (last_pipeline != VK_NULL_HANDLE && last_layout != nullptr) {
      pipeline_out = last_pipeline;
      pipeline_layout_out = last_layout;
      if (pipeline_handle_out) {
        *pipeline_handle_out = const_cast<Pipeline*>(&last_pipeline_->second);
      }
      return true;
    }
  }
  auto it = pipelines_.find(description);
  if (it == pipelines_.end()) {
    it = pipelines_.emplace(description, Pipeline()).first;
  }
  if (it->second.pipeline.load(std::memory_order_acquire) == VK_NULL_HANDLE) {
    if (!LinkOfflinePipeline(full_description, *it)) {
      pipelines_.erase(it);
      return false;
    }
  }
  last_pipeline_ = &*it;
  pipeline_out = it->second.pipeline.load(std::memory_order_acquire);
  pipeline_layout_out = it->second.pipeline_layout.load(std::memory_order_acquire);
  if (pipeline_handle_out) {
    *pipeline_handle_out = &it->second;
  }
  return pipeline_out != VK_NULL_HANDLE && pipeline_layout_out != nullptr;
}

VulkanShader* VulkanPipelineCache::GetOfflineVertexFetchTemplate(VulkanShader& vertex_shader,
                                                                 bool analyze_template) {
  if (!offline_vertex_fetch_ || vertex_shader.type() != xenos::ShaderType::kVertex) {
    return nullptr;
  }
  if (vertex_shader.is_offline_vertex_fetch_template()) {
    if (analyze_template && !vertex_shader.is_ucode_analyzed()) {
      vertex_shader.AnalyzeUcode(ucode_disasm_buffer_);
    }
    return &vertex_shader;
  }
  if (vertex_shader.offline_vertex_fetch_template_known()) {
    VulkanShader* template_shader = vertex_shader.offline_vertex_fetch_template();
    if (template_shader && analyze_template && !template_shader->is_ucode_analyzed()) {
      template_shader->AnalyzeUcode(ucode_disasm_buffer_);
    }
    return template_shader;
  }
  if (!vertex_shader.is_ucode_analyzed()) {
    vertex_shader.AnalyzeUcode(ucode_disasm_buffer_);
  }
  const std::vector<uint32_t>& offsets = vertex_shader.vertex_fetch_instruction_offsets();
  const std::vector<uint32_t>& ucode = vertex_shader.ucode_data();
  bool eligible = !offsets.empty() &&
                  offsets.size() <= SpirvShaderTranslator::kMaxRuntimeVertexFetchSlots;
  const char* fallback_reason = offsets.size() > SpirvShaderTranslator::kMaxRuntimeVertexFetchSlots
                                    ? "too many vertex fetches"
                                    : nullptr;
  std::vector<uint32_t> normalized;
  if (eligible) {
    normalized = ucode;
    for (uint32_t offset : offsets) {
      uint32_t* words = normalized.data() + size_t(offset) * 3;
      if (size_t(offset) * 3 + 3 > normalized.size() || (words[0] & (UINT32_C(1) << 18))) {
        // Out of the microcode, or a relative destination register.
        eligible = false;
        fallback_reason = (words[0] & (UINT32_C(1) << 18)) ? "a relative destination register"
                                                           : "a fetch outside the microcode";
        break;
      }
      // Kept: the opcode, the index source register (relative or not) and swizzle, the
      // must-be-one bit, and the predication. Everything a title rewrites per vertex layout is
      // cleared.
      words[0] &= UINT32_C(0x1F) | (UINT32_C(0x3F) << 5) | (UINT32_C(1) << 11) |
                  (UINT32_C(1) << 19) | (UINT32_C(3) << 30);
      words[1] &= UINT32_C(1) << 31;
      words[2] &= UINT32_C(1) << 31;
    }
  }
  VulkanShader* template_shader = nullptr;
  if (eligible) {
    // Hashed in the guest byte order, as every shader.
    std::vector<uint32_t> guest(normalized.size());
    rex::memory::copy_and_swap(guest.data(), normalized.data(), normalized.size());
    uint64_t hash = XXH3_64bits(guest.data(), guest.size() * sizeof(uint32_t));
    if (hash == vertex_shader.ucode_data_hash()) {
      // Already in the cleared form (from the game's files): its own template.
      template_shader = &vertex_shader;
    } else {
      template_shader = LoadShader(xenos::ShaderType::kVertex, guest.data(),
                                   uint32_t(guest.size()), hash);
    }
    if (!template_shader->is_offline_vertex_fetch_template()) {
      template_shader->SetIsOfflineVertexFetchTemplate();
      ++offline_vertex_fetch_template_count_;
    }
    if (analyze_template && !template_shader->is_ucode_analyzed()) {
      template_shader->AnalyzeUcode(ucode_disasm_buffer_);
    }
  }
  if (fallback_reason) {
    // It still works, as stock: a translation (and its libraries) per vertex layout the game makes.
    ++offline_vertex_fetch_fallback_count_;
    REXGPU_INFO("[offline] Vertex shader {:016X} ({} vertex fetches) keeps a translation per vertex "
                "layout: {}",
                vertex_shader.ucode_data_hash(), offsets.size(), fallback_reason);
  }
  vertex_shader.SetOfflineVertexFetchTemplate(template_shader);
  return template_shader;
}

void VulkanPipelineCache::CollectOfflineStoredCentroidMasks(
    const std::vector<PipelineStoredDescription>& stored) {
  offline_stored_centroid_masks_.clear();
  if (!REXCVAR_GET(vulkan_offline_stored_centroid_masks)) {
    return;
  }
  size_t mask_count = 0;
  for (const PipelineStoredDescription& stored_description : stored) {
    const PipelineDescription& d = stored_description.description;
    if (!d.pixel_shader_hash) {
      continue;
    }
    const SpirvShaderTranslator::Modification modification(d.pixel_shader_modification);
    const uint32_t inputs = modification.pixel.interpolator_mask;
    const uint32_t centroid = modification.pixel.interpolators_centroid & inputs;
    uint32_t offline_centroid;
    if (modification.pixel.offline) {
      // Written by the offline path: the mask is of the offline translation's inputs already.
      offline_centroid = centroid;
    } else {
      // A stock description: its inputs are those the vertex shader also writes. Only a mixed
      // pattern says something new (none and all are predicted anyway); the interpolators outside
      // its inputs are taken as sampled at the centroid, past the pattern's last center one.
      if (!centroid || centroid == inputs) {
        continue;
      }
      const uint32_t center = inputs & ~centroid;
      offline_centroid = ~center & 0xFFFFu;
    }
    if (!offline_centroid) {
      continue;
    }
    std::vector<uint32_t>& masks = offline_stored_centroid_masks_[d.pixel_shader_hash];
    if (std::find(masks.begin(), masks.end(), offline_centroid) == masks.end()) {
      masks.push_back(offline_centroid);
      ++mask_count;
    }
  }
  if (mask_count) {
    REXGPU_INFO("[offline] {} centroid masks of {} pixel shaders from {} stored pipelines "
                "(vulkan_offline_stored_centroid_masks)",
                mask_count, offline_stored_centroid_masks_.size(), stored.size());
  }
}

void VulkanPipelineCache::GetOfflinePredictedModifications(
    const Shader& shader, std::vector<uint64_t>& modifications_out) const {
  modifications_out.clear();
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  if (shader.type() == xenos::ShaderType::kVertex) {
    SpirvShaderTranslator::Modification modification(
        shader_translator_->GetDefaultVertexShaderModification(
            shader.GetDynamicAddressableRegisterCount(0), Shader::HostVertexShaderType::kVertex));
    uint32_t interpolator_count = GetOfflineVertexShaderInterpolatorCount(shader);
    modification.vertex.interpolator_mask = (uint32_t(1) << interpolator_count) - 1;
    modification.vertex.offline = 1;
    modification.vertex.runtime_vertex_fetch =
        uint32_t(static_cast<const VulkanShader&>(shader).is_offline_vertex_fetch_template());
    modification.vertex.vertex_kill_and =
        uint32_t(device_properties.shaderCullDistance &&
                 (shader.writes_point_size_edge_flag_kill_vertex() & 0b100));
    modifications_out.push_back(modification.value);
    if (shader.writes_point_size_edge_flag_kill_vertex() & 0b001) {
      // Point lists with the size from the shader.
      modification.vertex.output_point_parameters = 1;
      modifications_out.push_back(modification.value);
    }
  } else {
    SpirvShaderTranslator::Modification modification(
        shader_translator_->GetDefaultPixelShaderModification(
            shader.GetDynamicAddressableRegisterCount(0)));
    reg::SQ_PROGRAM_CNTL sq_program_cntl;
    sq_program_cntl.value = 0;
    reg::SQ_CONTEXT_MISC sq_context_misc;
    sq_context_misc.value = 0;
    uint32_t param_gen_pos;
    modification.pixel.interpolator_mask =
        shader.GetInterpolatorInputMask(sq_program_cntl, sq_context_misc, param_gen_pos);
    modification.pixel.offline = 1;
    // With multisampling and SQ_CONTEXT_MISC sc_sample_cntl "centroids only", every input is
    // sampled at the centroid (a Centroid decoration in the translation). "Centers and
    // centroids" (a per-interpolator pattern) is not predicted.
    const uint32_t centroid_variants =
        (modification.pixel.interpolator_mask && REXCVAR_GET(vulkan_offline_centroid_variants))
            ? 2
            : 1;
    // vulkan_offline_param_gen_variants: also a translation without the per-draw pixel parameters
    // and input count.
    const uint32_t param_gen_variants = REXCVAR_GET(vulkan_offline_param_gen_variants) ? 2 : 1;
    const bool early_hint_variant =
        render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
        shader.implicit_early_z_write_allowed();
    // Centroid masks: none, all, and each per-interpolator pattern (vulkan_offline_centroid_patterns)
    // that gives a mask of its own for this shader's inputs.
    std::vector<uint32_t> centroid_masks;
    const uint32_t input_mask = modification.pixel.interpolator_mask;
    for (uint32_t centroid = 0; centroid < centroid_variants; ++centroid) {
      centroid_masks.push_back(centroid ? input_mask : 0);
    }
    if (centroid_variants > 1) {
      const std::string patterns = REXCVAR_GET(vulkan_offline_centroid_patterns);
      size_t start = 0;
      while (start < patterns.size()) {
        size_t end = patterns.find(',', start);
        if (end == std::string::npos) end = patterns.size();
        const std::string item = patterns.substr(start, end - start);
        start = end + 1;
        char* parse_end = nullptr;
        const unsigned long center = std::strtoul(item.c_str(), &parse_end, 16);
        if (parse_end == item.c_str()) continue;
        const uint32_t mask = input_mask & ~uint32_t(center);
        if (std::find(centroid_masks.begin(), centroid_masks.end(), mask) == centroid_masks.end()) {
          centroid_masks.push_back(mask);
        }
      }
    }
    // The masks of this shader's stored pipelines (vulkan_offline_stored_centroid_masks).
    if (input_mask) {
      if (auto it = offline_stored_centroid_masks_.find(shader.ucode_data_hash());
          it != offline_stored_centroid_masks_.end()) {
        for (uint32_t stored_mask : it->second) {
          const uint32_t mask = stored_mask & input_mask;
          if (std::find(centroid_masks.begin(), centroid_masks.end(), mask) ==
              centroid_masks.end()) {
            centroid_masks.push_back(mask);
          }
        }
      }
    }
    for (uint32_t centroid_mask : centroid_masks) {
      modification.pixel.interpolators_centroid = centroid_mask;
      for (uint32_t static_inputs = 0; static_inputs < param_gen_variants; ++static_inputs) {
        modification.pixel.offline_static_inputs = static_inputs;
        modification.pixel.depth_stencil_mode =
            SpirvShaderTranslator::Modification::DepthStencilMode::kNoModifiers;
        modifications_out.push_back(modification.value);
        if (early_hint_variant) {
          modification.pixel.depth_stencil_mode =
              SpirvShaderTranslator::Modification::DepthStencilMode::kEarlyHint;
          modifications_out.push_back(modification.value);
        }
      }
    }
  }
}

uint32_t VulkanPipelineCache::PrepareOfflineShader(VulkanShader& shader,
                                                   SpirvShaderTranslator& translator,
                                                   string::StringBuffer& disasm_buffer,
                                                   bool during_play) {
  if (!shader.is_ucode_analyzed()) {
    shader.AnalyzeUcode(disasm_buffer);
  }
  std::vector<uint64_t> modifications;
  GetOfflinePredictedModifications(shader, modifications);
  const ui::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->properties();
  uint32_t made = 0;
  for (uint64_t modification_value : modifications) {
    auto* translation =
        static_cast<VulkanShader::VulkanTranslation*>(shader.GetOrCreateTranslation(
            modification_value));
    if (!translation->is_translated()) {
      if (!TranslateAnalyzedShader(translator, *translation)) {
        continue;
      }
    }
    if (!translation->is_valid()) {
      continue;
    }
    SpirvShaderTranslator::Modification modification(modification_value);
    PipelineDescription description;
    PipelineCreationArguments creation_arguments;
    // The libraries made here only use the parts of the description and arguments for their
    // own type (the full layout is not needed: each library has its own).
    if (shader.type() == xenos::ShaderType::kVertex) {
      description.vertex_shader_hash = shader.ucode_data_hash();
      description.vertex_shader_modification = modification_value;
      creation_arguments.vertex_shader = translation;
      PipelineGeometryShader geometry_shaders[4] = {PipelineGeometryShader::kNone};
      uint32_t geometry_shader_count = 1;
      if (device_properties.geometryShader && REXCVAR_GET(vulkan_offline_geometry_variants)) {
        if (modification.vertex.output_point_parameters) {
          // The point size variant is only for point lists.
          geometry_shaders[0] = PipelineGeometryShader::kPointList;
        } else {
          geometry_shaders[geometry_shader_count++] = PipelineGeometryShader::kRectangleList;
          geometry_shaders[geometry_shader_count++] = PipelineGeometryShader::kPointList;
          geometry_shaders[geometry_shader_count++] = PipelineGeometryShader::kQuadList;
        }
      } else if (modification.vertex.output_point_parameters) {
        continue;
      }
      for (uint32_t i = 0; i < geometry_shader_count; ++i) {
        description.geometry_shader = geometry_shaders[i];
        switch (geometry_shaders[i]) {
          case PipelineGeometryShader::kPointList:
            description.primitive_topology = PipelinePrimitiveTopology::kPointList;
            break;
          case PipelineGeometryShader::kQuadList:
            description.primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
            break;
          default:
            description.primitive_topology = PipelinePrimitiveTopology::kTriangleList;
            break;
        }
        creation_arguments.geometry_shader = VK_NULL_HANDLE;
        GeometryShaderKey geometry_shader_key;
        if (GetGeometryShaderKey(description.geometry_shader, modification,
                                 SpirvShaderTranslator::Modification(0), geometry_shader_key)) {
          geometry_shader_key.offline = 1;
          geometry_shader_key.has_point_coordinates =
              uint32_t(description.geometry_shader == PipelineGeometryShader::kPointList);
          {
            std::lock_guard<std::recursive_mutex> lock(offline_shared_caches_mutex_);
            creation_arguments.geometry_shader = GetGeometryShader(geometry_shader_key);
          }
          if (creation_arguments.geometry_shader == VK_NULL_HANDLE) {
            continue;
          }
        }
        if (GetOrCreateOfflineLibrary(OfflineLibraryType::kPreRasterization, description,
                                      creation_arguments, during_play) != VK_NULL_HANDLE) {
          ++made;
        }
      }
    } else {
      description.pixel_shader_hash = shader.ucode_data_hash();
      description.pixel_shader_modification = modification_value;
      // 1x with attachments, for the key when the sample count is not dynamic.
      description.render_pass_key.msaa_samples = xenos::MsaaSamples::k1X;
      description.render_pass_key.depth_and_color_used = 0b1;
      creation_arguments.pixel_shader = translation;
      // The builder needs a vertex shader stage; any valid one: the library takes only the
      // fragment stage.
      creation_arguments.vertex_shader = nullptr;
      if (GetOrCreateOfflineLibrary(OfflineLibraryType::kFragmentShader, description,
                                    creation_arguments, during_play) != VK_NULL_HANDLE) {
        ++made;
      }
    }
  }
  return made;
}

uint32_t VulkanPipelineCache::PrepareOfflineShaderNow(VulkanShader& shader) {
  if (!offline_) {
    return 0;
  }
  VulkanShader* template_shader = GetOfflineVertexFetchTemplate(shader);
  VulkanShader& prepared = template_shader ? *template_shader : shader;
  WaitForOfflineShaderPrepared(prepared);
  if (prepared.offline_prepared()) {
    return 0;
  }
  prepared.SetOfflinePrepared();
  return PrepareOfflineShader(prepared, *shader_translator_, ucode_disasm_buffer_, false);
}

void VulkanPipelineCache::PrepareLoadedShaderInBackground(VulkanShader& shader) {
  if (!offline_) {
    return;
  }
  if (shader.offline_prepared() || shader.offline_preparing().load(std::memory_order_acquire)) {
    return;
  }
  // A vertex shader's libraries are made for its cleared-fetch template: when the template is
  // already prepared, so is this layout.
  if (shader.type() == xenos::ShaderType::kVertex) {
    VulkanShader* template_shader = GetOfflineVertexFetchTemplate(shader);
    VulkanShader& prepared = template_shader ? *template_shader : shader;
    if (prepared.offline_prepared() ||
        prepared.offline_preparing().load(std::memory_order_acquire)) {
      return;
    }
  }
  PrepareOfflineShaderInBackground(shader);
}

void VulkanPipelineCache::PrepareOfflineShaderInBackground(VulkanShader& shader) {
  if (!offline_) {
    return;
  }
  if (!REXCVAR_GET(vulkan_offline_background)) {
    const auto start = std::chrono::steady_clock::now();
    uint32_t libraries = PrepareOfflineShaderNow(shader);
    REXGPU_INFO("[offline] Game-made {} shader {:016X}: {} pipeline libraries in {:.1f} ms",
                shader.type() == xenos::ShaderType::kVertex ? "vertex" : "pixel",
                shader.ucode_data_hash(), libraries, ElapsedUs(start) / 1000.0);
    return;
  }
  // The template (made and analyzed here, on the processor thread, as the shader map isn't
  // shared with the background thread).
  VulkanShader* template_shader = GetOfflineVertexFetchTemplate(shader);
  VulkanShader& prepared = template_shader ? *template_shader : shader;
  if (!prepared.is_ucode_analyzed()) {
    prepared.AnalyzeUcode(ucode_disasm_buffer_);
  }
  // vulkan_offline_vertex_fetch_baked: the game-made shader's own translation, after its template
  // (draws use the template until this one is ready).
  VulkanShader* baked = nullptr;
  if (&prepared != &shader && offline_vertex_fetch_baked_ && !shader.offline_prepared()) {
    shader.SetOfflinePrepared();
    shader.offline_preparing().store(true, std::memory_order_release);
    baked = &shader;
  }
  if (prepared.offline_prepared() || prepared.offline_preparing().load()) {
    if (&prepared != &shader) {
      REXGPU_INFO("[offline] Game-made vertex shader {:016X}: template {:016X} already prepared",
                  shader.ucode_data_hash(), prepared.ucode_data_hash());
    }
    if (baked) {
      {
        std::lock_guard<std::mutex> lock(offline_background_mutex_);
        offline_background_queue_.push_back(baked);
        StartOfflineBackgroundThreadsLocked();
      }
      offline_background_cond_.notify_all();
    }
    return;
  }
  prepared.SetOfflinePrepared();
  prepared.offline_preparing().store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(offline_background_mutex_);
    if (baked) {
      offline_background_queue_.push_back(baked);
    }
    if (prepared.type() == xenos::ShaderType::kVertex &&
        REXCVAR_GET(vulkan_offline_background_vertex_first)) {
      // Before the first queued pixel shader, after the vertex shaders already queued.
      auto it = std::find_if(offline_background_queue_.begin(), offline_background_queue_.end(),
                             [](const VulkanShader* queued) {
                               return queued->type() != xenos::ShaderType::kVertex;
                             });
      offline_background_queue_.insert(it, &prepared);
    } else {
      offline_background_queue_.push_back(&prepared);
    }
    StartOfflineBackgroundThreadsLocked();
  }
  offline_background_cond_.notify_all();
}

void VulkanPipelineCache::StartOfflineBackgroundThreadsLocked() {
  if (!offline_background_threads_.empty()) {
    return;
  }
  offline_background_shutdown_ = false;
  // A few threads: a game makes its shaders in bursts, and some drivers take 100+ ms each.
  uint32_t thread_count = std::clamp(rex::thread::logical_processor_count() / 4, 1u, 4u);
  for (uint32_t i = 0; i < thread_count; ++i) {
    std::unique_ptr<rex::thread::Thread> thread =
        rex::thread::Thread::Create({}, [this]() { OfflineBackgroundThread(); });
    assert_not_null(thread);
    thread->set_name("Vulkan Offline Game Shaders");
    offline_background_threads_.push_back(std::move(thread));
  }
}

void VulkanPipelineCache::OfflineBackgroundThread() {
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  SpirvShaderTranslator translator(
      SpirvShaderTranslator::Features(vulkan_device),
      render_target_cache_.msaa_2x_attachments_supported(),
      render_target_cache_.msaa_2x_no_attachments_supported(),
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock,
      render_target_cache_.draw_resolution_scale_x(),
      render_target_cache_.draw_resolution_scale_y());
  string::StringBuffer disasm_buffer;
  while (true) {
    VulkanShader* shader = nullptr;
    OfflineOptimizedLink link;
    bool have_link = false;
    {
      std::unique_lock<std::mutex> lock(offline_background_mutex_);
      offline_background_cond_.wait(lock, [this]() {
        return offline_background_shutdown_ || !offline_background_queue_.empty() ||
               !offline_optimized_link_queue_.empty();
      });
      if (offline_background_shutdown_) {
        return;
      }
      // Shaders first: a draw may be waiting for one; an optimised link only replaces a pipeline
      // that already works.
      if (!offline_background_queue_.empty()) {
        shader = offline_background_queue_.front();
        offline_background_queue_.pop_front();
      } else {
        link = offline_optimized_link_queue_.front();
        offline_optimized_link_queue_.pop_front();
        have_link = true;
      }
    }
    if (have_link) {
      MakeOfflineOptimizedLink(link);
      if (link.linked != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lock(offline_background_mutex_);
        offline_optimized_links_done_.push_back(link);
        offline_optimized_links_done_pending_.store(true, std::memory_order_release);
      }
      continue;
    }
    const auto start = std::chrono::steady_clock::now();
    uint32_t libraries = PrepareOfflineShader(*shader, translator, disasm_buffer, false);
    REXGPU_INFO("[offline] Game-made {} shader {:016X}: {} pipeline libraries in {:.1f} ms "
                "(background)",
                shader->type() == xenos::ShaderType::kVertex ? "vertex" : "pixel",
                shader->ucode_data_hash(), libraries, ElapsedUs(start) / 1000.0);
    {
      std::lock_guard<std::mutex> lock(offline_background_mutex_);
      shader->offline_preparing().store(false, std::memory_order_release);
    }
    offline_background_cond_.notify_all();
  }
}

void VulkanPipelineCache::WaitForOfflineShaderPreparedSlow(VulkanShader& shader) {
  const auto start = std::chrono::steady_clock::now();
  // Still queued (the background threads haven't reached it): take it and make its libraries
  // here, instead of waiting for every shader queued before it. A game that makes hundreds of
  // shaders at once on a cold driver cache (GRAW 2's front end compiles ~770 at boot, ~3 s each)
  // otherwise holds its first draws for many minutes.
  bool taken = false;
  {
    std::lock_guard<std::mutex> lock(offline_background_mutex_);
    auto it = std::find(offline_background_queue_.begin(), offline_background_queue_.end(),
                        &shader);
    if (it != offline_background_queue_.end()) {
      offline_background_queue_.erase(it);
      taken = true;
    }
  }
  if (taken && REXCVAR_GET(vulkan_offline_draw_needed_only)) {
    // The draw makes the libraries it uses itself (made while playing), the others are made as
    // draws use them.
    {
      std::lock_guard<std::mutex> lock(offline_background_mutex_);
      shader.offline_preparing().store(false, std::memory_order_release);
    }
    offline_background_cond_.notify_all();
    ++offline_stats_.background_waits;
    REXGPU_INFO("[offline] A draw needed shader {:016X} before the background reached it: only "
                "the libraries draws use are made (vulkan_offline_draw_needed_only)",
                shader.ucode_data_hash());
    return;
  }
  if (taken) {
    const uint32_t libraries =
        PrepareOfflineShader(shader, *shader_translator_, ucode_disasm_buffer_, false);
    {
      std::lock_guard<std::mutex> lock(offline_background_mutex_);
      shader.offline_preparing().store(false, std::memory_order_release);
    }
    offline_background_cond_.notify_all();
    ++offline_stats_.background_waits;
    REXGPU_INFO("[offline] A draw needed shader {:016X} before the background reached it: {} "
                "pipeline libraries in {:.1f} ms on the GPU thread",
                shader.ucode_data_hash(), libraries, ElapsedUs(start) / 1000.0);
    return;
  }
  {
    std::unique_lock<std::mutex> lock(offline_background_mutex_);
    offline_background_cond_.wait(
        lock, [&shader]() { return !shader.offline_preparing().load(std::memory_order_acquire); });
  }
  ++offline_stats_.background_waits;
  REXGPU_INFO("[offline] Waited {:.1f} ms for the background pipeline libraries of shader {:016X}",
              ElapsedUs(start) / 1000.0, shader.ucode_data_hash());
}

void VulkanPipelineCache::ShutdownOfflineBackground() {
  if (offline_background_threads_.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(offline_background_mutex_);
    offline_background_shutdown_ = true;
    offline_background_queue_.clear();
    offline_optimized_link_queue_.clear();
  }
  offline_background_cond_.notify_all();
  for (const auto& thread : offline_background_threads_) {
    rex::thread::Wait(thread.get(), false);
  }
  offline_background_threads_.clear();
  // Optimised links made but never swapped in.
  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  for (const OfflineOptimizedLink& link : offline_optimized_links_done_) {
    vulkan_device->functions().vkDestroyPipeline(vulkan_device->device(), link.linked, nullptr);
  }
  offline_optimized_links_done_.clear();
  offline_optimized_links_done_pending_.store(false, std::memory_order_relaxed);
}

void VulkanPipelineCache::PrepareOfflineLibraries(
    const std::vector<PipelineStoredDescription>& stored_pipelines) {
  const auto start = std::chrono::steady_clock::now();
  std::vector<VulkanShader*> shaders;
  shaders.reserve(shaders_.size());
  for (const auto& shader_pair : shaders_) {
    shaders.push_back(shader_pair.second);
  }
  // vulkan_offline_vertex_fetch: vertex shaders are prepared in their cleared form, once for all
  // their vertex layouts.
  if (offline_vertex_fetch_) {
    std::vector<VulkanShader*> stored_shaders = std::move(shaders);
    shaders.clear();
    std::unordered_set<VulkanShader*> shaders_added;
    size_t baked_count = 0;
    for (VulkanShader* shader : stored_shaders) {
      VulkanShader* template_shader = GetOfflineVertexFetchTemplate(*shader);
      VulkanShader* prepared = template_shader ? template_shader : shader;
      if (shaders_added.insert(prepared).second) {
        shaders.push_back(prepared);
      }
      // vulkan_offline_vertex_fetch_baked: the stored shader's own translation too.
      if (template_shader && offline_vertex_fetch_baked_ && shaders_added.insert(shader).second) {
        shaders.push_back(shader);
        ++baked_count;
      }
    }
    if (offline_vertex_fetch_baked_) {
      REXGPU_INFO("[offline] {} stored vertex shaders also prepared with their own vertex layout "
                  "(vulkan_offline_vertex_fetch_baked)",
                  baked_count);
    }
    REXGPU_INFO("[offline] Vertex fetch from the system constants: {} stored shaders, {} to prepare, "
                "{} vertex shader templates, {} vertex shaders with a translation per layout",
                stored_shaders.size(), shaders.size(), offline_vertex_fetch_template_count_,
                offline_vertex_fetch_fallback_count_);
  }
  // Vertex input libraries: one per topology class.
  {
    PipelineCreationArguments creation_arguments;
    PipelineDescription description;
    for (PipelinePrimitiveTopology topology :
         {PipelinePrimitiveTopology::kPointList, PipelinePrimitiveTopology::kLineList,
          PipelinePrimitiveTopology::kTriangleList, PipelinePrimitiveTopology::kPatchList}) {
      description.primitive_topology = topology;
      GetOrCreateOfflineLibrary(OfflineLibraryType::kVertexInput, description, creation_arguments,
                                false);
    }
  }
  // The fragment shader library of draws without a pixel shader (depth only, or no
  // rasterization; sample rate shading is only for the float24 depth modes, not offline).
  {
    PipelineCreationArguments creation_arguments;
    PipelineDescription description;
    description.render_pass_key.msaa_samples = xenos::MsaaSamples::k1X;
    description.render_pass_key.depth_and_color_used = 0b1;
    GetOrCreateOfflineLibrary(OfflineLibraryType::kFragmentShader, description,
                              creation_arguments, false);
  }
  // Fragment output libraries for the render states of the stored pipelines, including those whose
  // shaders the game compiles while it runs: the output library depends only on the render state
  // (attachment formats, blend, sample count), not on the shader microcode, so it can be made now
  // and the first draw of a game-compiled shader makes no library at all.
  {
    PipelineCreationArguments creation_arguments;
    for (const PipelineStoredDescription& stored : stored_pipelines) {
      GetOrCreateOfflineLibrary(OfflineLibraryType::kFragmentOutput, stored.description,
                                creation_arguments, false);
    }
  }
  if (shaders.empty()) {
    return;
  }

  uint32_t logical_processor_count = rex::thread::logical_processor_count();
  if (!logical_processor_count) {
    logical_processor_count = 6;
  }
  size_t thread_count;
  if (REXCVAR_GET(vulkan_pipeline_creation_threads) <= 0) {
    thread_count = std::max(logical_processor_count * 3 / 4, uint32_t(1));
  } else {
    thread_count = std::min(uint32_t(REXCVAR_GET(vulkan_pipeline_creation_threads)),
                            logical_processor_count);
  }
  thread_count = std::min(thread_count, shaders.size());

  const std::string progress_file = REXCVAR_GET(shader_build_progress_file);
  std::mutex progress_lock;
  std::chrono::steady_clock::time_point progress_written{};
  auto write_progress = [&](size_t done, bool last) {
    if (progress_file.empty()) {
      return;
    }
    std::unique_lock<std::mutex> lock(progress_lock, std::defer_lock);
    if (last) {
      lock.lock();
    } else if (!lock.try_lock()) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!last && now - progress_written < std::chrono::milliseconds(50)) {
      return;
    }
    progress_written = now;
    if (FILE* f = rex::filesystem::OpenFile(rex::to_path(progress_file), "wb")) {
      fmt::print(f, "{} {}\n", done, shaders.size());
      fclose(f);
    }
  };
  write_progress(0, true);

  const ui::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  std::atomic<size_t> next_index(0);
  std::atomic<size_t> done_count(0);
  std::atomic<uint32_t> library_count(0);
  auto worker = [&]() {
    SpirvShaderTranslator translator(
        SpirvShaderTranslator::Features(vulkan_device),
        render_target_cache_.msaa_2x_attachments_supported(),
        render_target_cache_.msaa_2x_no_attachments_supported(), edram_fragment_shader_interlock,
        render_target_cache_.draw_resolution_scale_x(),
        render_target_cache_.draw_resolution_scale_y());
    string::StringBuffer disasm_buffer;
    while (true) {
      size_t index = next_index.fetch_add(1);
      if (index >= shaders.size()) {
        break;
      }
      shaders[index]->SetOfflinePrepared();
      library_count.fetch_add(PrepareOfflineShader(*shaders[index], translator, disasm_buffer,
                                                   false));
      write_progress(done_count.fetch_add(1) + 1, false);
    }
  };
  if (thread_count <= 1) {
    worker();
  } else {
    std::vector<std::unique_ptr<rex::thread::Thread>> threads;
    threads.reserve(thread_count);
    for (size_t i = 0; i < thread_count; ++i) {
      std::unique_ptr<rex::thread::Thread> thread = rex::thread::Thread::Create({}, worker);
      assert_not_null(thread);
      thread->set_name("Vulkan Offline Libraries");
      threads.push_back(std::move(thread));
    }
    for (const auto& thread : threads) {
      rex::thread::Wait(thread.get(), false);
    }
  }
  write_progress(shaders.size(), true);
  REXGPU_INFO(
      "[offline] Prepared {} pipeline libraries for {} stored shaders on {} threads in {:.0f} ms",
      library_count.load(), shaders.size(), thread_count, ElapsedUs(start) / 1000.0);
}

}  // namespace rex::graphics::vulkan
