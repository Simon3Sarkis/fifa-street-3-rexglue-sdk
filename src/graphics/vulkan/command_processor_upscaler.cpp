/**
 * Temporal upscaling (NVIDIA DLSS) for emulated frames.
 *
 * A game made for the Xbox 360 has no motion vectors and no camera jitter, so they're made here,
 * as the Super Mario Odyssey port does (MIT, Peiikai / LAS Recomp):
 * - Jitter: scene draws (those into the scene's render targets) get their viewport moved by a
 *   sub-pixel Halton offset.
 * - Camera: the world -> clip matrix the game's scene shaders read (upscaler_vp_constant).
 * - Depth and object ids: when the scene's colour is resolved (once per predicated-tiling band),
 *   the depth buffer and its stencil are copied out. A game that writes an object id to stencil
 *   (Forza Motorsport 3: one value per car) gets per-object motion: each id's world matrix is read
 *   from the draws that write it (upscaler_object_world_constant), so a pixel of a moving car is
 *   moved with its car, not with the scenery.
 * - HUD: a game that draws its HUD first and then the scene behind it with one composite draw
 *   (upscaler_composite_ps; Forza: the tone mapping pass, blended under the HUD's alpha) has the HUD
 *   copied out before that draw, and the draw made to replace instead of blend, so the frame holds
 *   the scene alone. At the swap the scene is upscaled and the HUD drawn over it as the game would.
 *
 * Everything runs in the command processor's own submissions; NGX calls go through deferred
 * command buffer callbacks with the real command buffer.
 */

#include <rex/graphics/vulkan/command_processor.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <map>
#include <set>

#include <rex/cvar.h>
#include <rex/filesystem.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/vulkan/render_target_cache.h>
#include <rex/graphics/vulkan/texture_cache.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/ngx.h>
#include <rex/ui/vulkan/presenter.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_STRING(upscaler, "off", "GPU/Upscaling",
                      "Temporal upscaler for the game's 3D scene: off or dlss (NVIDIA RTX). The HUD "
                      "is drawn over the result at the screen's size. Needs the game's "
                      "upscaler_* settings (the port's config sets them)");
REXCVAR_DEFINE_STRING(upscaler_composite_ps, "", "GPU/Upscaling",
                      "Pixel shader ucode hash (hex) of the draw that composites the scene under the "
                      "already drawn HUD (Forza Motorsport 3: its tone mapping pass)");
REXCVAR_DEFINE_INT32(upscaler_vp_constant, -1, "GPU/Upscaling",
                     "First vertex shader float constant of the world -> clip matrix (4 rows, D3D "
                     "row vectors) that the scene's draws read; -1 = none (no upscaling)");
REXCVAR_DEFINE_INT32(upscaler_object_world_constant, -1, "GPU/Upscaling",
                     "First vertex shader float constant of an object's world matrix, read from draws "
                     "that write a stencil object id; -1 = camera motion only");
REXCVAR_DEFINE_BOOL(upscaler_jitter, true, "GPU/Upscaling",
                    "Move the scene by a sub-pixel offset every frame (the upscaler needs it; off "
                    "only for tests)");
REXCVAR_DEFINE_INT32(upscaler_debug_view, 0, "GPU/Upscaling",
                     "Tests: 0 picture, 1 motion vectors, 2 depth, 3 stencil object ids, 4 HUD only, "
                     "5 scene without the upscaler");


namespace rex::graphics::vulkan {

namespace {

constexpr uint32_t kObjects = 256;        // stencil values
constexpr uint32_t kMatrixFloats = 16;
// The buffer the motion pass reads: clip -> world now, world -> clip then, then one world-now ->
// world-then matrix per stencil value.
constexpr VkDeviceSize kObjectBufferSize = sizeof(float) * kMatrixFloats * (2 + kObjects);

using Matrix = std::array<double, 16>;  // row-major, D3D row vectors (v * M)

Matrix Multiply(const Matrix& a, const Matrix& b) {
  Matrix r{};
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      double v = 0;
      for (int k = 0; k < 4; ++k) {
        v += a[i * 4 + k] * b[k * 4 + j];
      }
      r[i * 4 + j] = v;
    }
  }
  return r;
}

bool Invert(const Matrix& m, Matrix& out) {
  double a[4][8];
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 8; ++c) {
      a[r][c] = c < 4 ? m[r * 4 + c] : (c - 4 == r ? 1.0 : 0.0);
    }
  }
  for (int i = 0; i < 4; ++i) {
    int pivot = i;
    for (int r = i + 1; r < 4; ++r) {
      if (std::fabs(a[r][i]) > std::fabs(a[pivot][i])) {
        pivot = r;
      }
    }
    if (std::fabs(a[pivot][i]) < 1e-12) {
      return false;
    }
    for (int c = 0; c < 8; ++c) {
      std::swap(a[i][c], a[pivot][c]);
    }
    const double d = a[i][i];
    for (int c = 0; c < 8; ++c) {
      a[i][c] /= d;
    }
    for (int r = 0; r < 4; ++r) {
      if (r != i) {
        const double f = a[r][i];
        for (int c = 0; c < 8; ++c) {
          a[r][c] -= f * a[i][c];
        }
      }
    }
  }
  for (int r = 0; r < 4; ++r) {
    for (int c = 0; c < 4; ++c) {
      out[r * 4 + c] = a[r][c + 4];
      if (!std::isfinite(out[r * 4 + c])) {
        return false;
      }
    }
  }
  return true;
}

Matrix Identity() {
  Matrix m{};
  m[0] = m[5] = m[10] = m[15] = 1.0;
  return m;
}

// Four float constants starting at `first` as a matrix (rows = registers).
bool ReadMatrix(const RegisterFile& regs, int32_t first, Matrix& out) {
  if (first < 0 || first + 4 > 256) {
    return false;
  }
  for (uint32_t i = 0; i < 16; ++i) {
    float v;
    std::memcpy(&v, &regs.values[XE_GPU_REG_SHADER_CONSTANT_000_X + uint32_t(first) * 4 + i], 4);
    if (!std::isfinite(v)) {
      return false;
    }
    out[i] = v;
  }
  return true;
}

float Halton(uint32_t index, uint32_t base) {
  float value = 0, weight = 1;
  while (index) {
    weight /= float(base);
    value += weight * float(index % base);
    index /= base;
  }
  return value;
}

uint64_t ParseHash(const std::string& text) {
  return text.empty() ? 0 : std::strtoull(text.c_str(), nullptr, 16);
}

const char kCaptureDepthMs[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2DMS src_depth;
layout(set = 0, binding = 1) uniform usampler2DMS src_stencil;
layout(set = 0, binding = 2, r32f) uniform writeonly image2D dst_depth;
layout(set = 0, binding = 3, r8ui) uniform writeonly uimage2D dst_stencil;
layout(push_constant) uniform P { ivec4 src; ivec4 dst; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (p.x >= pc.src.z || p.y >= pc.src.w) return;
  ivec2 s = pc.src.xy + p, d = pc.dst.xy + p;
  imageStore(dst_depth, d, vec4(texelFetch(src_depth, s, 0).r));
  imageStore(dst_stencil, d, uvec4(texelFetch(src_stencil, s, 0).r));
}
)";

const char kCaptureDepthSs[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src_depth;
layout(set = 0, binding = 1) uniform usampler2D src_stencil;
layout(set = 0, binding = 2, r32f) uniform writeonly image2D dst_depth;
layout(set = 0, binding = 3, r8ui) uniform writeonly uimage2D dst_stencil;
layout(push_constant) uniform P { ivec4 src; ivec4 dst; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (p.x >= pc.src.z || p.y >= pc.src.w) return;
  ivec2 s = pc.src.xy + p, d = pc.dst.xy + p;
  imageStore(dst_depth, d, vec4(texelFetch(src_depth, s, 0).r));
  imageStore(dst_stencil, d, uvec4(texelFetch(src_stencil, s, 0).r));
}
)";

const char kCaptureColorMs[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2DMS src;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;
layout(push_constant) uniform P { ivec4 src; ivec4 dst; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (p.x >= pc.src.z || p.y >= pc.src.w) return;
  ivec2 s = pc.src.xy + p;
  vec4 c = vec4(0.0);
  // dst.z samples, dst.w apart (2x MSAA on a 4x image uses samples 0 and 3).
  for (int i = 0; i < pc.dst.z; ++i) c += texelFetch(src, s, i * pc.dst.w);
  imageStore(dst, pc.dst.xy + p, c / float(max(pc.dst.z, 1)));
}
)";

const char kCaptureColorSs[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;
layout(push_constant) uniform P { ivec4 src; ivec4 dst; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (p.x >= pc.src.z || p.y >= pc.src.w) return;
  imageStore(dst, pc.dst.xy + p, texelFetch(src, pc.src.xy + p, 0));
}
)";

const char kPrepare[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src;
layout(set = 0, binding = 1, rgba8) uniform writeonly image2D dst;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  if (any(greaterThanEqual(p, imageSize(dst)))) return;
  imageStore(dst, p, vec4(texelFetch(src, p, 0).rgb, 1.0));
}
)";

const char kMotion[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D depth;
layout(set = 0, binding = 1) uniform usampler2D stencil;
layout(set = 0, binding = 2, rg16f) uniform writeonly image2D motion;
layout(std430, set = 0, binding = 3) readonly buffer M { mat4 m[]; } mats;
layout(push_constant) uniform P { vec4 jitter_size; vec4 z; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  vec2 size = pc.jitter_size.zw;
  if (p.x >= int(size.x) || p.y >= int(size.y)) return;
  vec2 ndc = ((vec2(p) + 0.5) / size) * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
  // The scene was drawn moved by the jitter: where it really projects.
  ndc -= pc.jitter_size.xy * vec2(2.0, -2.0) / size;
  // The stored depth as the game's clip z (its viewport may store 1 - z).
  float z = (texelFetch(depth, p, 0).r - pc.z.y) / pc.z.x;
  vec4 w = mats.m[0] * vec4(ndc, z, 1.0);
  vec2 mv = vec2(0.0);
  if (abs(w.w) > 1e-8) {
    vec4 world = vec4(w.xyz / w.w, 1.0);
    uint id = texelFetch(stencil, p, 0).r;
    if (id != 0u) world = mats.m[2u + id] * world;
    vec4 then = mats.m[1] * world;
    if (then.w > 1e-6) mv = (then.xy / then.w - ndc) * size * vec2(0.5, -0.5);
  }
  imageStore(motion, p, vec4(clamp(mv, -size, size), 0.0, 0.0));
}
)";

const char kComposite[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D base;
layout(set = 0, binding = 1) uniform sampler2D hud;
layout(set = 0, binding = 2, rgba8) uniform writeonly image2D dst;
layout(set = 0, binding = 3) uniform sampler2D motion;
layout(set = 0, binding = 4) uniform sampler2D depth;
layout(set = 0, binding = 5) uniform usampler2D stencil;
layout(push_constant) uniform P { ivec4 mode; } pc;
void main() {
  ivec2 p = ivec2(gl_GlobalInvocationID.xy);
  ivec2 size = imageSize(dst);
  if (any(greaterThanEqual(p, size))) return;
  vec2 uv = (vec2(p) + 0.5) / vec2(size);
  vec4 h = pc.mode.y != 0 ? vec4(0.0) : texture(hud, uv);
  vec3 c = texture(base, uv).rgb;
  if (pc.mode.x == 1) {
    vec2 mv = texture(motion, uv).rg;
    c = vec3(0.5 + mv.x / 32.0, 0.5 + mv.y / 32.0, 0.5);
  } else if (pc.mode.x == 2) {
    c = vec3(sqrt(texture(depth, uv).r));
  } else if (pc.mode.x == 3) {
    ivec2 ss = textureSize(stencil, 0);
    uint id = texelFetch(stencil, ivec2(uv * vec2(ss)), 0).r;
    c = id == 0u ? vec3(0.2) : vec3(float(id & 7u) / 7.0, float((id >> 3) & 7u) / 7.0, float(id >> 6) / 3.0);
  } else if (pc.mode.x == 4) {
    c = vec3(0.0);
  }
  // As the game blends its scene under the HUD: scene * (1 - HUD alpha) + HUD.
  imageStore(dst, p, vec4(h.rgb + c * (1.0 - h.a), 1.0));
}
)";

}  // namespace

struct VulkanCommandProcessor::Upscaler {
  struct Image {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
  };
  struct Pass {
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
  };

  bool initialized = false;
  bool broken = false;  // set-up failed: never again until the context is rebuilt
  VkSampler nearest = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
  Pass capture_depth_ms, capture_depth_ss, capture_color_ms, capture_color_ss, prepare, motion,
      composite;
  Image depth, stencil, hud, color, motion_vectors, output, composite_image;
  VkImageLayout composite_layout = VK_IMAGE_LAYOUT_GENERAL;
  std::array<VkBuffer, kMaxFramesInFlight> object_buffers{};
  std::array<VkDeviceMemory, kMaxFramesInFlight> object_memory{};
  std::array<void*, kMaxFramesInFlight> object_mapping{};

  // This frame.
  uint64_t frame = 0;
  bool have_vp = false;
  Matrix vp{};
  std::map<uint32_t, std::map<Matrix, uint32_t>> object_votes;
  bool depth_captured = false;
  std::set<int32_t> captured_bands;  // guest rows of the predicated-tiling bands taken
  float z_scale = 1.0f, z_offset = 0.0f;  // viewport depth mapping of the scene's draws
  float frame_z_scale = 1.0f, frame_z_offset = 0.0f;  // as the depth was taken
  bool hud_captured = false;
  bool blend_replaced = false;
  uint32_t frame_width = 0, frame_height = 0;  // the scene's size, host pixels
  float jitter[2] = {};
  float frame_jitter[2] = {};  // the jitter the scene was drawn with

  // The last upscaled frame.
  bool history = false;
  uint64_t history_frame = 0;
  Matrix previous_vp{};
  std::map<uint32_t, Matrix> previous_objects;
  uint32_t jitter_index = 0;

  // NGX.
  bool ngx_ready = false;
  bool ngx_failed = false;
  ui::vulkan::ngx::Parameters* ngx_parameters = nullptr;
  ui::vulkan::ngx::Feature* feature = nullptr;
  uint32_t feature_in_w = 0, feature_in_h = 0, feature_out_w = 0, feature_out_h = 0;
  bool feature_inverted = false;
  uint64_t evaluations = 0;
};

void VulkanCommandProcessor::UpscalerDeleter::operator()(Upscaler* upscaler) const {
  delete upscaler;
}

namespace {

void ImageBarrier(const ui::vulkan::VulkanDevice::Functions& dfn, VkCommandBuffer cb, VkImage image,
                  VkImageAspectFlags aspect, VkImageLayout old_layout, VkImageLayout new_layout,
                  VkPipelineStageFlags src_stage, VkAccessFlags src_access,
                  VkPipelineStageFlags dst_stage, VkAccessFlags dst_access) {
  VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  barrier.srcAccessMask = src_access;
  barrier.dstAccessMask = dst_access;
  barrier.oldLayout = old_layout;
  barrier.newLayout = new_layout;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {aspect, 0, 1, 0, 1};
  dfn.vkCmdPipelineBarrier(cb, src_stage ? src_stage : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dst_stage,
                           0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// Everything written before, visible to everything after (between the host passes).
void FullBarrier(const ui::vulkan::VulkanDevice::Functions& dfn, VkCommandBuffer cb) {
  VkMemoryBarrier barrier = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
  barrier.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  dfn.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0,
                           nullptr);
}

VkWriteDescriptorSet ImageWrite(uint32_t binding, VkDescriptorType type,
                                const VkDescriptorImageInfo* info) {
  VkWriteDescriptorSet write = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
  write.dstBinding = binding;
  write.descriptorCount = 1;
  write.descriptorType = type;
  write.pImageInfo = info;
  return write;
}

}  // namespace

// Upscaling is wanted and the game told us enough to do it.
static bool UpscalerWanted() {
  return REXCVAR_GET(upscaler) == "dlss" && REXCVAR_GET(upscaler_vp_constant) >= 0 &&
         !REXCVAR_GET(upscaler_composite_ps).empty();
}

void VulkanCommandProcessor::UpscalerOnDraw(const Shader& vertex_shader, const Shader* pixel_shader,
                                            bool& blend_replaced, uint32_t& blend_restore) {
  upscaler_jitter_draw_ = false;
  blend_replaced = false;
  if (!UpscalerWanted() || render_target_cache_->GetPath() !=
                               RenderTargetCache::Path::kHostRenderTargets) {
    return;
  }
  if (!upscaler_) {
    upscaler_.reset(new Upscaler());
  }
  Upscaler& u = *upscaler_;
  if (u.broken || u.ngx_failed) {
    return;
  }
  if (u.frame != frame_current_) {
    u.frame = frame_current_;
    u.have_vp = false;
    u.object_votes.clear();
    u.depth_captured = false;
    u.captured_bands.clear();
    u.hud_captured = false;
    u.blend_replaced = false;
    // This frame's jitter (Halton 2, 3; the sequence length for the input / output ratio).
    const uint32_t phases = 32;
    u.jitter_index = (u.jitter_index + 1) % phases;
    if (REXCVAR_GET(upscaler_jitter)) {
      u.jitter[0] = Halton(u.jitter_index + 1, 2) - 0.5f;
      u.jitter[1] = Halton(u.jitter_index + 1, 3) - 0.5f;
    } else {
      u.jitter[0] = u.jitter[1] = 0.0f;
    }
  }

  const RegisterFile& regs = *register_file_;
  const auto surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  const auto color_info = regs.Get<reg::RB_COLOR_INFO>();
  const auto depth_control = regs.Get<reg::RB_DEPTHCONTROL>();
  const uint64_t ps_hash = pixel_shader ? pixel_shader->ucode_data_hash() : 0;

  // The composite of the scene under the HUD: copy the HUD out first, then replace, not blend.
  static std::string composite_text;
  static uint64_t composite_hash = 0;
  if (composite_text != REXCVAR_GET(upscaler_composite_ps)) {
    composite_text = REXCVAR_GET(upscaler_composite_ps);
    composite_hash = ParseHash(composite_text);
  }
  if (ps_hash && ps_hash == composite_hash) {
    if (!u.depth_captured || !u.initialized) {
      return;  // no scene this frame (or not set up yet): leave the frame as it is
    }
    ui::vulkan::VulkanDevice::Functions const& dfn = GetVulkanDevice()->functions();
    VulkanRenderTargetCache::HostTargetView target;
    if (!render_target_cache_->GetLastUpdateHostTarget(1, target) || !target.view ||
        target.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
      return;
    }
    const auto window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
    const uint32_t scale_y = texture_cache_->draw_resolution_scale_y();
    const int32_t band_y = -window_offset.window_y_offset * int32_t(scale_y);
    const int32_t rows = std::min<int32_t>(int32_t(target.height), int32_t(u.frame_height) - band_y);
    const int32_t cols = std::min<int32_t>(int32_t(target.width), int32_t(u.frame_width));
    if (rows <= 0 || cols <= 0 || band_y < 0) {
      return;
    }
    const bool ms = target.samples != VK_SAMPLE_COUNT_1_BIT;
    const Upscaler::Pass& pass = ms ? u.capture_color_ms : u.capture_color_ss;
    const int32_t samples = std::min<int32_t>(
        int32_t(target.samples),
        int32_t(1u << uint32_t(surface_info.msaa_samples)));
    const int32_t sample_step = samples == 2 && target.samples == VK_SAMPLE_COUNT_4_BIT ? 3 : 1;
    EndRenderPass();
    SubmitBarriers(true);
    VkSampler nearest = u.nearest;
    VkImageView hud_view = u.hud.view;
    deferred_command_buffer_.CmdCallback([&dfn, target, pass, nearest, hud_view, band_y, rows, cols,
                                          samples, sample_step](VkCommandBuffer cb) {
      ImageBarrier(dfn, cb, target.image, VK_IMAGE_ASPECT_COLOR_BIT, target.layout,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, target.stage_mask, target.access_mask,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
      VkDescriptorImageInfo src = {nearest, target.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo dst = {VK_NULL_HANDLE, hud_view, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet writes[] = {
          ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src),
          ImageWrite(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst)};
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, 2, writes);
      const int32_t constants[8] = {0, 0, cols, rows, 0, band_y, samples, sample_step};
      dfn.vkCmdPushConstants(cb, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants),
                             constants);
      dfn.vkCmdDispatch(cb, (uint32_t(cols) + 7) / 8, (uint32_t(rows) + 7) / 8, 1);
      ImageBarrier(dfn, cb, target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, target.layout,
                   VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                   target.stage_mask ? target.stage_mask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   target.access_mask);
    });
    current_external_compute_pipeline_ = VK_NULL_HANDLE;
    u.hud_captured = true;
    // src ONE, dst ZERO for colour and alpha: the scene alone.
    blend_restore = regs.values[XE_GPU_REG_RB_BLENDCONTROL0];
    register_file_->values[XE_GPU_REG_RB_BLENDCONTROL0] = 0x00010001;
    blend_replaced = true;
    u.blend_replaced = true;
    return;
  }

  // Scene draws: into a floating-point colour target of frame width, with depth or stencil.
  const xenos::ColorRenderTargetFormat format = color_info.color_format;
  const bool float_target =
      format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
      format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16 ||
      format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT;
  if (!float_target || surface_info.surface_pitch < 1024 ||
      !(depth_control.z_enable || depth_control.stencil_enable)) {
    return;
  }
  upscaler_jitter_draw_ = u.initialized && u.history_frame + 1 >= frame_current_;
  // The camera and the depth mapping from the draws that write depth (the opaque scene).
  if (depth_control.z_enable && depth_control.z_write_enable) {
    Matrix vp;
    if (ReadMatrix(regs, REXCVAR_GET(upscaler_vp_constant), vp)) {
      u.vp = vp;
      u.have_vp = true;
    }
    std::memcpy(&u.z_scale, &regs.values[XE_GPU_REG_PA_CL_VPORT_ZSCALE], 4);
    std::memcpy(&u.z_offset, &regs.values[XE_GPU_REG_PA_CL_VPORT_ZOFFSET], 4);
  }
  // Stencil: an object id write (replace with a value below 0x80, all bits; 0 = scenery), or a draw that changes
  // stencil otherwise - before the first of those in a band, the band's depth and object ids are
  // complete (Forza: after the opaque scene, decals and particles use stencil bits of their own).
  const auto stencil = regs.Get<reg::RB_STENCILREFMASK>();
  const bool stencil_written =
      depth_control.stencil_enable && stencil.stencilwritemask != 0 &&
      (depth_control.stencilfail != xenos::StencilOp::kKeep ||
       depth_control.stencilzpass != xenos::StencilOp::kKeep ||
       depth_control.stencilzfail != xenos::StencilOp::kKeep);
  const bool id_write = depth_control.stencil_enable &&
                        depth_control.stencilzpass == xenos::StencilOp::kReplace &&
                        depth_control.stencilfail == xenos::StencilOp::kKeep &&
                        stencil.stencilwritemask == 0xFF && stencil.stencilref < 0x80;
  const int32_t band_y = -regs.Get<reg::PA_SC_WINDOW_OFFSET>().window_y_offset;
  if (stencil_written && !id_write && u.initialized && u.frame_width &&
      !u.captured_bands.count(band_y)) {
    UpscalerCaptureDepth();
  }
  // An object id: that object's world matrix (the one most of its draws use).
  const int32_t world_constant = REXCVAR_GET(upscaler_object_world_constant);
  Matrix world;
  if (id_write && stencil.stencilref != 0 && world_constant >= 0 &&
      ReadMatrix(regs, world_constant, world)) {
    ++u.object_votes[stencil.stencilref][world];
  }
  (void)vertex_shader;
}

void VulkanCommandProcessor::UpscalerJitterViewport(VkViewport& viewport) const {
  if (upscaler_jitter_draw_ && upscaler_) {
    viewport.x += upscaler_->jitter[0];
    viewport.y += upscaler_->jitter[1];
  }
}

void VulkanCommandProcessor::UpscalerOnResolve() {
  if (!upscaler_ || !UpscalerWanted() || upscaler_->broken || upscaler_->ngx_failed) {
    return;
  }
  Upscaler& u = *upscaler_;
  if (u.frame != frame_current_ || !u.have_vp) {
    return;
  }
  const RegisterFile& regs = *register_file_;
  const auto copy_control = regs.Get<reg::RB_COPY_CONTROL>();
  if (copy_control.copy_src_select >= 4 || copy_control.copy_command != xenos::CopyCommand::kRaw &&
                                               copy_control.copy_command !=
                                                   xenos::CopyCommand::kConvert) {
    return;
  }
  const uint32_t color_reg = copy_control.copy_src_select == 0
                                 ? XE_GPU_REG_RB_COLOR_INFO
                                 : XE_GPU_REG_RB_COLOR1_INFO + copy_control.copy_src_select - 1;
  reg::RB_COLOR_INFO color_info;
  color_info.value = regs.values[color_reg];
  const xenos::ColorRenderTargetFormat format = color_info.color_format;
  if (format != xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT &&
      format != xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16 &&
      format != xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT) {
    return;
  }
  const auto dest_pitch = regs.Get<reg::RB_COPY_DEST_PITCH>();
  if (dest_pitch.copy_dest_pitch < 640 || dest_pitch.copy_dest_height < 360) {
    return;
  }

  // The scene's colour is being resolved: its depth and stencil, for this band.
  if (!u.initialized) {
    u.initialized = true;  // the resources are made below, on the first scene
  }
  const uint32_t scale_x = texture_cache_->draw_resolution_scale_x();
  const uint32_t scale_y = texture_cache_->draw_resolution_scale_y();
  const uint32_t width = dest_pitch.copy_dest_pitch * scale_x;
  const uint32_t height = dest_pitch.copy_dest_height * scale_y;
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const auto& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  // (Re)make the resources for this size.
  auto destroy_image = [&](Upscaler::Image& image) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image.view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image.image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image.memory);
    image.width = image.height = 0;
  };
  auto make_image = [&](Upscaler::Image& image, uint32_t w, uint32_t h, VkFormat format,
                        VkImageUsageFlags usage) -> bool {
    if (image.image && image.width == w && image.height == h) {
      return true;
    }
    destroy_image(image);
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {w, h, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device, info, ui::vulkan::util::MemoryPurpose::kDeviceLocal, image.image,
            image.memory)) {
      return false;
    }
    VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = image.image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = format;
    view_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(device, &view_info, nullptr, &image.view) != VK_SUCCESS) {
      return false;
    }
    image.format = format;
    image.width = w;
    image.height = h;
    VkImage handle = image.image;
    deferred_command_buffer_.CmdCallback([&dfn, handle](VkCommandBuffer cb) {
      ImageBarrier(dfn, cb, handle, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    });
    return true;
  };

  if (!u.nearest) {
    // One-time set-up: samplers, pipelines, the object matrix buffers.
    if (!GetVulkanDevice()->extensions().ext_KHR_push_descriptor ||
        !GetVulkanDevice()->properties().shaderStorageImageExtendedFormats) {
      REXGPU_WARN("Upscaler: needs VK_KHR_push_descriptor and storage image extended formats");
      u.broken = true;
      return;
    }
    VkSamplerCreateInfo sampler_info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.maxLod = 0.0f;
    dfn.vkCreateSampler(device, &sampler_info, nullptr, &u.nearest);
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
    dfn.vkCreateSampler(device, &sampler_info, nullptr, &u.linear);
    auto make_pass = [&](Upscaler::Pass& pass, const char* source,
                         std::initializer_list<VkDescriptorType> bindings,
                         uint32_t push_size) -> bool {
      std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
      for (VkDescriptorType type : bindings) {
        VkDescriptorSetLayoutBinding b = {};
        b.binding = uint32_t(layout_bindings.size());
        b.descriptorType = type;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        layout_bindings.push_back(b);
      }
      VkDescriptorSetLayoutCreateInfo set_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
      set_info.bindingCount = uint32_t(layout_bindings.size());
      set_info.pBindings = layout_bindings.data();
      if (dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &pass.set_layout) !=
          VK_SUCCESS) {
        return false;
      }
      VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
      VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layout_info.setLayoutCount = 1;
      layout_info.pSetLayouts = &pass.set_layout;
      layout_info.pushConstantRangeCount = push_size ? 1 : 0;
      layout_info.pPushConstantRanges = &push;
      if (dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &pass.layout) != VK_SUCCESS) {
        return false;
      }
      std::vector<uint32_t> spirv;
      std::string error;
      if (!CompileGlslToSpirv(VK_SHADER_STAGE_COMPUTE_BIT, source, spirv, error)) {
        REXGPU_ERROR("Upscaler: shader compilation failed: {}", error);
        return false;
      }
      pass.pipeline = ui::vulkan::util::CreateComputePipeline(
          vulkan_device, pass.layout, spirv.data(), sizeof(uint32_t) * spirv.size());
      return pass.pipeline != VK_NULL_HANDLE;
    };
    constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    constexpr VkDescriptorType kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bool ok =
        make_pass(u.capture_depth_ms, kCaptureDepthMs, {kSampled, kSampled, kStorage, kStorage}, 32) &&
        make_pass(u.capture_depth_ss, kCaptureDepthSs, {kSampled, kSampled, kStorage, kStorage}, 32) &&
        make_pass(u.capture_color_ms, kCaptureColorMs, {kSampled, kStorage}, 32) &&
        make_pass(u.capture_color_ss, kCaptureColorSs, {kSampled, kStorage}, 32) &&
        make_pass(u.prepare, kPrepare, {kSampled, kStorage}, 0) &&
        make_pass(u.motion, kMotion,
                  {kSampled, kSampled, kStorage, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER}, 32) &&
        make_pass(u.composite, kComposite,
                  {kSampled, kSampled, kStorage, kSampled, kSampled, kSampled}, 16);
    for (uint32_t i = 0; ok && i < kMaxFramesInFlight; ++i) {
      ok = ui::vulkan::util::CreateDedicatedAllocationBuffer(
               vulkan_device, kObjectBufferSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
               ui::vulkan::util::MemoryPurpose::kUpload, u.object_buffers[i],
               u.object_memory[i]) &&
           dfn.vkMapMemory(device, u.object_memory[i], 0, VK_WHOLE_SIZE, 0,
                           &u.object_mapping[i]) == VK_SUCCESS;
    }
    if (!ok) {
      REXGPU_ERROR("Upscaler: set-up failed, off until the next start");
      u.broken = true;
      return;
    }
  }
  constexpr VkImageUsageFlags kUsage =
      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  EndRenderPass();
  if (!make_image(u.depth, width, height, VK_FORMAT_R32_SFLOAT, kUsage) ||
      !make_image(u.stencil, width, height, VK_FORMAT_R8_UINT, kUsage) ||
      !make_image(u.hud, width, height, VK_FORMAT_R8G8B8A8_UNORM, kUsage) ||
      !make_image(u.color, width, height, VK_FORMAT_R8G8B8A8_UNORM, kUsage) ||
      !make_image(u.motion_vectors, width, height, VK_FORMAT_R16G16_SFLOAT, kUsage)) {
    REXGPU_ERROR("Upscaler: images for {}x{} not made, off until the next start", width, height);
    u.broken = true;
    return;
  }
  u.frame_width = width;
  u.frame_height = height;

  // Not taken yet in this band (no draw changed stencil after the scene): now.
  if (!u.captured_bands.count(-regs.Get<reg::PA_SC_WINDOW_OFFSET>().window_y_offset)) {
    UpscalerCaptureDepth();
  }
}

void VulkanCommandProcessor::UpscalerCaptureDepth() {
  Upscaler& u = *upscaler_;
  const RegisterFile& regs = *register_file_;
  const uint32_t scale_y = texture_cache_->draw_resolution_scale_y();
  const uint32_t width = u.frame_width, height = u.frame_height;
  const auto& dfn = GetVulkanDevice()->functions();
  VulkanRenderTargetCache::HostTargetView target;
  if (!render_target_cache_->GetLastUpdateHostTarget(0, target) || !target.view ||
      !target.view_stencil || target.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
    return;
  }
  const auto window_offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  const int32_t band_y = -window_offset.window_y_offset * int32_t(scale_y);
  const int32_t rows = std::min<int32_t>(int32_t(target.height), int32_t(height) - band_y);
  const int32_t cols = std::min<int32_t>(int32_t(target.width), int32_t(width));
  if (rows <= 0 || cols <= 0 || band_y < 0) {
    return;
  }
  static int logged = 0;
  if (logged < 12) {
    ++logged;
    REXGPU_INFO("Upscaler: frame {} scene {}x{}, depth target {}x{} ({} samples, base {}, format {}, layout {}), band at {}",
                frame_current_, width, height, target.width, target.height, uint32_t(target.samples),
                target.edram_base_tiles, uint32_t(target.format), uint32_t(target.layout), band_y);
  }
  const Upscaler::Pass& pass =
      target.samples != VK_SAMPLE_COUNT_1_BIT ? u.capture_depth_ms : u.capture_depth_ss;
  SubmitBarriers(true);
  VkSampler nearest = u.nearest;
  VkImageView depth_view = u.depth.view, stencil_view = u.stencil.view;
  deferred_command_buffer_.CmdCallback([&dfn, target, pass, nearest, depth_view, stencil_view, band_y,
                                        rows, cols](VkCommandBuffer cb) {
    const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    ImageBarrier(dfn, cb, target.image, aspect, target.layout,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, target.stage_mask,
                 target.access_mask, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
    VkDescriptorImageInfo src_depth = {nearest, target.view,
                                       VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo src_stencil = {nearest, target.view_stencil,
                                         VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo dst_depth = {VK_NULL_HANDLE, depth_view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo dst_stencil = {VK_NULL_HANDLE, stencil_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[] = {
        ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src_depth),
        ImageWrite(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src_stencil),
        ImageWrite(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst_depth),
        ImageWrite(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst_stencil)};
    dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass.pipeline);
    dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pass.layout, 0, 4, writes);
    const int32_t constants[8] = {0, 0, cols, rows, 0, band_y, 0, 0};
    dfn.vkCmdPushConstants(cb, pass.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants),
                           constants);
    dfn.vkCmdDispatch(cb, (uint32_t(cols) + 7) / 8, (uint32_t(rows) + 7) / 8, 1);
    ImageBarrier(dfn, cb, target.image, aspect, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                 target.layout, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT,
                 target.stage_mask ? target.stage_mask : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                 target.access_mask);
  });
  current_external_compute_pipeline_ = VK_NULL_HANDLE;
  u.depth_captured = true;
  u.captured_bands.insert(-window_offset.window_y_offset);
  u.frame_z_scale = u.z_scale;
  u.frame_z_offset = u.z_offset;
  u.frame_jitter[0] = u.jitter[0];
  u.frame_jitter[1] = u.jitter[1];
}

bool VulkanCommandProcessor::UpscalerEvaluate(VkImageView source_view, uint32_t width,
                                              uint32_t height, VkImageView& view_out,
                                              uint32_t& width_out, uint32_t& height_out) {
  if (!upscaler_ || !UpscalerWanted()) {
    return false;
  }
  Upscaler& u = *upscaler_;
  if (u.broken || u.frame != frame_current_ || !u.depth_captured || !u.have_vp ||
      width != u.frame_width || height != u.frame_height) {
    return false;
  }
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const auto& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  namespace ngx = ui::vulkan::ngx;
  const ngx::Api* api = ngx::Get();

  // NGX: once, on the first upscaled frame.
  if (!u.ngx_ready && !u.ngx_failed) {
    u.ngx_failed = true;
    if (api && vulkan_device->properties().vendorID == 0x10DE) {
      const std::wstring dir = rex::filesystem::GetExecutableFolder().wstring();
      const auto& ifn = vulkan_device->vulkan_instance()->functions();
      unsigned result = api->init(231313132ull, dir.c_str(),
                                  vulkan_device->vulkan_instance()->instance(),
                                  vulkan_device->physical_device(), device,
                                  ifn.vkGetInstanceProcAddr, ifn.vkGetDeviceProcAddr, 0x15, nullptr);
      int available = 0;
      if (result == 1) {
        ngx::Parameters* caps = nullptr;
        if (api->capabilities(&caps) == 1 && caps) {
          ngx::Api::GetInt(caps, "SuperSampling.Available", &available);
          api->destroy_parameters(caps);
        }
      }
      if (result == 1 && available && api->allocate_parameters(&u.ngx_parameters) == 1 &&
          u.ngx_parameters) {
        u.ngx_ready = true;
        u.ngx_failed = false;
        REXGPU_INFO("Upscaler: NVIDIA DLSS available");
      } else {
        REXGPU_WARN("Upscaler: NVIDIA DLSS unavailable (NGX init {:08X}, available {}); is "
                    "nvngx_dlss.dll next to the game?",
                    result, available);
        if (result == 1) {
          api->shutdown(device);
        }
      }
    } else {
      REXGPU_WARN("Upscaler: NVIDIA DLSS needs an NVIDIA RTX graphics card and driver");
    }
  }

  // The output: the screen's size at the frame's shape, never smaller than the input.
  uint32_t surface_w = 0, surface_h = 0;
  if (ui::Presenter* presenter = graphics_system_->presenter()) {
    presenter->GetSurfacePaintConnectionSize(surface_w, surface_h);
  }
  uint32_t out_w = width, out_h = height;
  if (surface_w && surface_h) {
    out_h = std::min(surface_h, uint32_t(uint64_t(surface_w) * height / width));
    out_w = uint32_t(uint64_t(out_h) * width / height);
  }
  if (out_w < width || out_h < height || out_w > 3 * width || out_h > 3 * height) {
    out_w = width;
    out_h = height;
  }

  constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  auto make_output = [&](Upscaler::Image& image, VkFormat format) -> bool {
    if (image.image && image.width == out_w && image.height == out_h) {
      return true;
    }
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image.view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image.image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image.memory);
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {out_w, out_h, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = kUsage;
    if (!ui::vulkan::util::CreateDedicatedAllocationImage(
            vulkan_device, info, ui::vulkan::util::MemoryPurpose::kDeviceLocal, image.image,
            image.memory)) {
      return false;
    }
    VkImageViewCreateInfo view_info = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    view_info.image = image.image;
    view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
    view_info.format = format;
    view_info.subresourceRange = ui::vulkan::util::InitializeSubresourceRange();
    if (dfn.vkCreateImageView(device, &view_info, nullptr, &image.view) != VK_SUCCESS) {
      return false;
    }
    image.format = format;
    image.width = out_w;
    image.height = out_h;
    VkImage handle = image.image;
    deferred_command_buffer_.CmdCallback([&dfn, handle](VkCommandBuffer cb) {
      ImageBarrier(dfn, cb, handle, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED,
                   VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0,
                   VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    });
    return true;
  };
  EndRenderPass();
  SubmitBarriers(true);
  if (!make_output(u.output, VK_FORMAT_R16G16B16A16_SFLOAT)) {
    u.broken = true;
    return false;
  }
  const bool new_composite = !u.composite_image.image || u.composite_image.width != out_w ||
                             u.composite_image.height != out_h;
  if (!make_output(u.composite_image, VK_FORMAT_R8G8B8A8_UNORM)) {
    u.broken = true;
    return false;
  }
  if (new_composite) {
    u.composite_layout = VK_IMAGE_LAYOUT_GENERAL;
  }

  // The DLSS feature for these sizes (made right away, in a submission of its own: ~35 ms once).
  bool dlss = u.ngx_ready && REXCVAR_GET(upscaler_debug_view) != 5;
  const bool depth_inverted = u.frame_z_scale < 0.0f;
  if (dlss && (!u.feature || u.feature_in_w != width || u.feature_in_h != height ||
               u.feature_out_w != out_w || u.feature_out_h != out_h ||
               u.feature_inverted != depth_inverted)) {
    AwaitAllQueueOperationsCompletion();
    if (u.feature) {
      api->release_feature(u.feature);
      u.feature = nullptr;
    }
    const double ratio = double(out_w) / double(width);
    // PerfQualityValue: 0 performance, 1 balanced, 2 quality, 3 ultra performance, 5 DLAA.
    const int quality = ratio <= 1.0 ? 5 : ratio <= 1.5 ? 2 : ratio <= 1.72 ? 1 : ratio <= 2.0 ? 0 : 3;
    ngx::Parameters* p = u.ngx_parameters;
    ngx::Api::SetUint(p, "CreationNodeMask", 1);
    ngx::Api::SetUint(p, "VisibilityNodeMask", 1);
    ngx::Api::SetUint(p, "Width", width);
    ngx::Api::SetUint(p, "Height", height);
    ngx::Api::SetUint(p, "OutWidth", out_w);
    ngx::Api::SetUint(p, "OutHeight", out_h);
    ngx::Api::SetInt(p, "PerfQualityValue", quality);
    // MVLowRes, and DepthInverted when the game's viewport stores 1 - z.
    ngx::Api::SetInt(p, "DLSS.Feature.Create.Flags", (1 << 1) | (depth_inverted ? 1 << 3 : 0));
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pool_info = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.queueFamilyIndex = vulkan_device->queue_family_graphics_compute();
    VkCommandBufferAllocateInfo cb_info = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_info.commandBufferCount = 1;
    VkFenceCreateInfo fence_info = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bool made = dfn.vkCreateCommandPool(device, &pool_info, nullptr, &pool) == VK_SUCCESS &&
                (cb_info.commandPool = pool,
                 dfn.vkAllocateCommandBuffers(device, &cb_info, &cb) == VK_SUCCESS) &&
                dfn.vkCreateFence(device, &fence_info, nullptr, &fence) == VK_SUCCESS &&
                dfn.vkBeginCommandBuffer(cb, &begin) == VK_SUCCESS;
    unsigned result = 0;
    if (made) {
      result = api->create_feature(cb, 1, p, &u.feature);
      made = dfn.vkEndCommandBuffer(cb) == VK_SUCCESS && result == 1 && u.feature;
    }
    if (made) {
      VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      submit.commandBufferCount = 1;
      submit.pCommandBuffers = &cb;
      VkResult submitted;
      {
        auto queue = vulkan_device->AcquireQueue(vulkan_device->queue_family_graphics_compute(), 0);
        submitted = dfn.vkQueueSubmit(queue.queue(), 1, &submit, fence);
      }
      made = submitted == VK_SUCCESS &&
             dfn.vkWaitForFences(device, 1, &fence, VK_TRUE, 10000000000ull) == VK_SUCCESS;
    }
    if (fence) dfn.vkDestroyFence(device, fence, nullptr);
    if (pool) dfn.vkDestroyCommandPool(device, pool, nullptr);
    if (!made) {
      REXGPU_ERROR("Upscaler: DLSS feature for {}x{} -> {}x{} not made (NGX {:08X})", width, height,
                   out_w, out_h, result);
      if (u.feature) {
        api->release_feature(u.feature);
        u.feature = nullptr;
      }
      u.ngx_failed = true;
      u.ngx_ready = false;
      dlss = false;
    } else {
      u.feature_in_w = width;
      u.feature_in_h = height;
      u.feature_out_w = out_w;
      u.feature_out_h = out_h;
      u.feature_inverted = depth_inverted;
      u.history = false;
      REXGPU_INFO("Upscaler: DLSS {}x{} -> {}x{} (quality mode {})", width, height, out_w, out_h,
                  quality);
    }
  }

  // The matrices: clip -> world now, world -> clip at the last upscaled frame, and per object id
  // world now -> world then.
  Matrix inverse_vp;
  bool reset = !u.history || u.history_frame + 1 != frame_current_ || !Invert(u.vp, inverse_vp);
  std::map<uint32_t, Matrix> objects;
  for (const auto& [id, votes] : u.object_votes) {
    const auto best = std::max_element(votes.begin(), votes.end(), [](const auto& a, const auto& b) {
      return a.second < b.second;
    });
    objects[id] = best->first;
  }
  float* mapped = static_cast<float*>(u.object_mapping[frame_current_ % kMaxFramesInFlight]);
  auto store = [&](uint32_t slot, const Matrix& m) {
    for (uint32_t i = 0; i < 16; ++i) {
      mapped[slot * 16 + i] = float(m[i]);
    }
  };
  store(0, reset ? Identity() : inverse_vp);
  store(1, reset ? Identity() : u.previous_vp);
  for (uint32_t id = 0; id < kObjects; ++id) {
    Matrix to_previous = Identity();
    auto now = objects.find(id);
    auto then = u.previous_objects.find(id);
    Matrix inverse_world;
    if (!reset && now != objects.end() && then != u.previous_objects.end() &&
        Invert(now->second, inverse_world)) {
      to_previous = Multiply(inverse_world, then->second);
    }
    store(2 + id, to_previous);
  }
  if (reset) {
    // Identity matrices give no motion: the history is dropped anyway.
    store(0, Identity());
    store(1, Identity());
  }

  const int32_t debug_view = REXCVAR_GET(upscaler_debug_view);
  const float jitter[2] = {u.frame_jitter[0], u.frame_jitter[1]};
  const float z_mapping[2] = {u.frame_z_scale != 0.0f ? u.frame_z_scale : 1.0f, u.frame_z_offset};
  VkBuffer object_buffer = u.object_buffers[frame_current_ % kMaxFramesInFlight];
  Upscaler::Pass prepare = u.prepare, motion = u.motion, composite = u.composite;
  Upscaler::Image color = u.color, depth = u.depth, stencil = u.stencil, motion_vectors =
                      u.motion_vectors, output = u.output, hud = u.hud, composite_image =
                      u.composite_image;
  VkSampler nearest = u.nearest, linear = u.linear;
  const VkImageLayout composite_old_layout = u.composite_layout;
  const bool hud_captured = u.hud_captured;
  ngx::Feature* feature = dlss ? u.feature : nullptr;
  ngx::Parameters* parameters = u.ngx_parameters;
  const uint64_t evaluation = ++u.evaluations;
  if (evaluation <= 3 || evaluation % 600 == 0) {
    REXGPU_INFO("Upscaler: frame {} evaluation {}: dlss {} feature {} reset {} jitter {:.3f},{:.3f} objects {}",
                frame_current_, evaluation, dlss, static_cast<void*>(feature), reset, jitter[0], jitter[1],
                u.previous_objects.size());
  }
  deferred_command_buffer_.CmdCallback([&dfn, api, source_view, prepare, motion, composite, color,
                                        depth, stencil, motion_vectors, output, hud,
                                        composite_image, nearest, linear, object_buffer, jitter,
                                        z_mapping,
                                        reset, feature, parameters, debug_view,
                                        composite_old_layout, hud_captured,
                                        evaluation](VkCommandBuffer cb) {
    // The frame's picture (the swap texture, read through its swizzled view) as plain RGBA8.
    FullBarrier(dfn, cb);
    {
      VkDescriptorImageInfo src = {nearest, source_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorImageInfo dst = {VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet writes[] = {
          ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src),
          ImageWrite(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst)};
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.layout, 0, 2,
                                    writes);
      dfn.vkCmdDispatch(cb, (color.width + 7) / 8, (color.height + 7) / 8, 1);
    }
    // Motion vectors.
    {
      VkDescriptorImageInfo z = {nearest, depth.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo s = {nearest, stencil.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo m = {VK_NULL_HANDLE, motion_vectors.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorBufferInfo b = {object_buffer, 0, kObjectBufferSize};
      VkWriteDescriptorSet writes[] = {
          ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &z),
          ImageWrite(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &s),
          ImageWrite(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &m),
          {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET}};
      writes[3].dstBinding = 3;
      writes[3].descriptorCount = 1;
      writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
      writes[3].pBufferInfo = &b;
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, motion.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, motion.layout, 0, 4,
                                    writes);
      const float constants[8] = {jitter[0],          jitter[1], float(depth.width), float(depth.height),
                                  z_mapping[0], z_mapping[1], 0.0f, 0.0f};
      dfn.vkCmdPushConstants(cb, motion.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants),
                             constants);
      dfn.vkCmdDispatch(cb, (depth.width + 7) / 8, (depth.height + 7) / 8, 1);
    }
    FullBarrier(dfn, cb);
    // DLSS.
    bool upscaled = false;
    if (feature) {
      auto resource = [](const Upscaler::Image& image, bool writable) {
        ngx::Resource r = {};
        r.data.image.view = image.view;
        r.data.image.image = image.image;
        r.data.image.range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        r.data.image.format = image.format;
        r.data.image.width = image.width;
        r.data.image.height = image.height;
        r.type = 0;
        r.writable = writable;
        return r;
      };
      ngx::Resource c = resource(color, false), d = resource(depth, false),
                    m = resource(motion_vectors, false), o = resource(output, true);
      ngx::Api::SetPtr(parameters, "Color", &c);
      ngx::Api::SetPtr(parameters, "Depth", &d);
      ngx::Api::SetPtr(parameters, "MotionVectors", &m);
      ngx::Api::SetPtr(parameters, "Output", &o);
      ngx::Api::SetFloat(parameters, "Jitter.Offset.X", jitter[0]);
      ngx::Api::SetFloat(parameters, "Jitter.Offset.Y", jitter[1]);
      ngx::Api::SetFloat(parameters, "Sharpness", 0.0f);
      ngx::Api::SetFloat(parameters, "MV.Scale.X", 1.0f);
      ngx::Api::SetFloat(parameters, "MV.Scale.Y", 1.0f);
      ngx::Api::SetFloat(parameters, "DLSS.Pre.Exposure", 1.0f);
      ngx::Api::SetFloat(parameters, "DLSS.Exposure.Scale", 1.0f);
      ngx::Api::SetFloat(parameters, "FrameTimeDeltaInMsec", 16.667f);
      ngx::Api::SetUint(parameters, "DLSS.Render.Subrect.Dimensions.Width", color.width);
      ngx::Api::SetUint(parameters, "DLSS.Render.Subrect.Dimensions.Height", color.height);
      ngx::Api::SetInt(parameters, "Reset", reset ? 1 : 0);
      const unsigned result = api->evaluate_feature(cb, feature, parameters, nullptr);
      upscaled = result == 1;
      if (!upscaled || evaluation == 1 || evaluation % 3600 == 0) {
        REXGPU_INFO("Upscaler: DLSS evaluation {} -> {:08X}", evaluation, result);
      }
      FullBarrier(dfn, cb);
    }
    // The HUD over the result (or over the plain picture when DLSS didn't run).
    if (composite_old_layout != VK_IMAGE_LAYOUT_GENERAL) {
      ImageBarrier(dfn, cb, composite_image.image, VK_IMAGE_ASPECT_COLOR_BIT, composite_old_layout,
                   VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                   VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                   VK_ACCESS_SHADER_WRITE_BIT);
    }
    {
      VkDescriptorImageInfo base = {linear, upscaled ? output.view : color.view,
                                    VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo h = {linear, hud.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo dst = {VK_NULL_HANDLE, composite_image.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo mv = {nearest, motion_vectors.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo z = {nearest, depth.view, VK_IMAGE_LAYOUT_GENERAL};
      VkDescriptorImageInfo s = {nearest, stencil.view, VK_IMAGE_LAYOUT_GENERAL};
      VkWriteDescriptorSet writes[] = {
          ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &base),
          ImageWrite(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &h),
          ImageWrite(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &dst),
          ImageWrite(3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &mv),
          ImageWrite(4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &z),
          ImageWrite(5, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &s)};
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, composite.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, composite.layout, 0, 6,
                                    writes);
      // Without a captured HUD this frame, the HUD image is an old one: none.
      const int32_t constants[4] = {debug_view, hud_captured ? 0 : 1, 0, 0};
      dfn.vkCmdPushConstants(cb, composite.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                             sizeof(constants), constants);
      dfn.vkCmdDispatch(cb, (composite_image.width + 7) / 8, (composite_image.height + 7) / 8, 1);
    }
    ImageBarrier(dfn, cb, composite_image.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_SHADER_READ_BIT);
  });
  current_external_compute_pipeline_ = VK_NULL_HANDLE;
  u.composite_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

  // This frame is the next one's history.
  u.history = true;
  u.history_frame = frame_current_;
  u.previous_vp = u.vp;
  u.previous_objects = std::move(objects);

  view_out = u.composite_image.view;
  width_out = out_w;
  height_out = out_h;
  return true;
}

void VulkanCommandProcessor::UpscalerShutdown() {
  if (!upscaler_) {
    return;
  }
  Upscaler& u = *upscaler_;
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const auto& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  namespace ngx = ui::vulkan::ngx;
  if (const ngx::Api* api = ngx::Get(); api && u.ngx_ready) {
    if (u.feature) {
      api->release_feature(u.feature);
    }
    if (u.ngx_parameters) {
      api->destroy_parameters(u.ngx_parameters);
    }
    api->shutdown(device);
  }
  for (Upscaler::Image* image : {&u.depth, &u.stencil, &u.hud, &u.color, &u.motion_vectors,
                                 &u.output, &u.composite_image}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
  }
  for (Upscaler::Pass* pass : {&u.capture_depth_ms, &u.capture_depth_ss, &u.capture_color_ms,
                               &u.capture_color_ss, &u.prepare, &u.motion, &u.composite}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pass->pipeline);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, pass->layout);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                           pass->set_layout);
  }
  for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
    if (u.object_mapping[i]) {
      dfn.vkUnmapMemory(device, u.object_memory[i]);
    }
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, u.object_buffers[i]);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, u.object_memory[i]);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, u.nearest);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, u.linear);
  upscaler_.reset();
}

}  // namespace rex::graphics::vulkan
