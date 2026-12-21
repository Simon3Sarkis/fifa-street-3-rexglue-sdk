/**
 * Temporal upscaling (NVIDIA DLSS, AMD FSR, Intel XeSS) of an emulated game's 3D scene.
 *
 * A game made for the Xbox 360 has no motion vectors, no camera jitter and one resolution, so all of
 * that is made here, after the Super Odyssey PC Recomp's approach (MIT):
 *
 * - The scene pass: the draws into one full-size colour + depth target that test depth, read a
 *   perspective world -> clip matrix from the vertex shader constants (upscaler_vp_constant) and come
 *   before anything drawn flat over them. While it runs, viewport and scissor are scaled, so the
 *   scene covers the top left part of its render targets at the upscaler's input resolution, moved
 *   by a sub-pixel jitter each frame.
 * - What moves by itself (upscaler_motion_shaders): the draws of those vertex shaders are noted, and
 *   drawn once more into the motion vectors with their vertices of this frame and the last one.
 *   Skinned meshes have both when the game exports them to alternating buffers.
 * - Its end: the first resolve out of it, or the first draw that isn't part of it (the HUD). Then
 *   colour and depth are read, motion vectors made from depth and the cameras of this frame and the
 *   last one, the picture upscaled, and the result written back over the whole render target, the
 *   depth stretched over the depth buffer. The game's own post processing, HUD and menus then carry
 *   on at full resolution without knowing.
 *
 * - A scene bigger than the console's EDRAM (1920 x 1080, 32:9) is drawn once for each part of the
 *   screen, every part resolved before the next one is drawn. The parts are collected in the
 *   upscaler's input and their resolves held back; after the last one the whole picture is upscaled,
 *   and each part put into the render targets and resolved again.
 *
 * A frame without such a pass (menus, movies) isn't touched. Everything runs in the command
 * processor's own submissions, through deferred command buffer callbacks.
 */

#include <rex/graphics/vulkan/command_processor.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/vulkan/render_target_cache.h>
#include <rex/graphics/vulkan/texture_cache.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/upscaler_sdk.h>
#include <rex/ui/vulkan/util.h>

REXCVAR_DEFINE_STRING(upscaler, "off", "GPU/Upscaling",
                      "Temporal upscaler for the game's 3D scene: off, dlss (NVIDIA RTX), fsr3 (any "
                      "graphics card), fsr4 (AMD RX 6000 and later) or xess (any recent graphics "
                      "card). Needs its maker's file next to the program and upscaler_vp_constant");
REXCVAR_DEFINE_STRING(upscaler_mode, "quality", "GPU/Upscaling",
                      "How much the upscaler has to fill in, input size of the picture's width and "
                      "height: native (100%, anti-aliasing only), quality (66.7%), balanced (58%), "
                      "performance (50%), ultra_performance (33.3%)");
REXCVAR_DEFINE_DOUBLE(upscaler_sharpness, 0.0, "GPU/Upscaling",
                      "Sharpening after the upscaler, 0 to 1");
REXCVAR_DEFINE_INT32(upscaler_vp_constant, -1, "GPU/Upscaling",
                     "First vertex shader float constant of the world -> clip matrix (4 rows, D3D "
                     "row vectors) that the scene's draws read; -1 = none (no upscaling)");
REXCVAR_DEFINE_STRING(upscaler_motion_shaders, "", "GPU/Upscaling",
                      "Vertex shaders of moving objects, for exact motion vectors: ucode hashes, "
                      "comma-separated, each with \":n\" when the object's matrix is in the float "
                      "constants from n on (without: its vertices are in the world already). The "
                      "position must be the first element of the first vertex buffer");
REXCVAR_DEFINE_BOOL(upscaler_jitter, true, "GPU/Upscaling",
                    "Move the scene by a sub-pixel offset every frame (the upscaler needs it; off "
                    "only for tests)");
REXCVAR_DEFINE_INT32(upscaler_debug_view, 0, "GPU/Upscaling",
                     "Tests: 0 picture, 1 motion vectors, 2 depth, 3 the input stretched without the "
                     "upscaler");

namespace rex::graphics::vulkan {

namespace sdk = ui::vulkan::upscaler_sdk;

namespace {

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


// A mesh once more, for its own motion: vertices as the guest stores them, now and a frame ago.
const char kMotionVs[] = R"(#version 450
layout(std430, set = 0, binding = 0) readonly buffer Now { uint now[]; };
layout(std430, set = 0, binding = 1) readonly buffer Then { uint then[]; };
layout(push_constant) uniform P {
  mat4 to_clip;
  mat4 to_clip_then;
  vec4 size_depth;   // xy: size, zw: host depth -> clip z / w
  uvec4 index;       // endian, offset, stride (dwords), vertex endian
  uvec4 first;       // the buffers' first dword, now and then; the last vertex
} pc;
layout(location = 0) out vec4 clip_now;
layout(location = 1) out vec4 clip_then;
uint swap(uint v, uint endian) {
  if (endian == 1u || endian == 2u) v = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
  if (endian == 2u || endian == 3u) v = (v << 16) | (v >> 16);
  return v;
}
void main() {
  uint i = min((swap(uint(gl_VertexIndex), pc.index.x) + pc.index.y) & 0xFFFFFFu, pc.first.z);
  uint a = pc.first.x + i * pc.index.z, b = pc.first.y + i * pc.index.z;
  uint e = pc.index.w;
  vec4 p = vec4(uintBitsToFloat(uvec3(swap(now[a], e), swap(now[a + 1u], e), swap(now[a + 2u], e))), 1.0);
  vec4 q = vec4(uintBitsToFloat(uvec3(swap(then[b], e), swap(then[b + 1u], e), swap(then[b + 2u], e))), 1.0);
  clip_now = pc.to_clip * p;
  clip_then = pc.to_clip_then * q;
  // The same depth as the scene's draw, a little nearer: this arithmetic isn't bit for bit the same.
  float z = (clip_now.z - pc.size_depth.w * clip_now.w) / pc.size_depth.z;
  gl_Position = vec4(clip_now.x, -clip_now.y, min(z * 1.003, clip_now.w), clip_now.w);
}
)";
const char kMotionFs[] = R"(#version 450
layout(set = 0, binding = 2) uniform sampler2D scene_depth;  // 1 - clip z / w
layout(push_constant) uniform P {
  mat4 to_clip;
  mat4 to_clip_then;
  vec4 size_depth;
} pc;
layout(location = 0) in vec4 clip_now;
layout(location = 1) in vec4 clip_then;
layout(location = 0) out vec2 motion;
void main() {
  if (clip_then.w <= 1e-6) discard;
  // Only what is seen (host depth grows towards the camera).
  float seen = 1.0 - texelFetch(scene_depth, ivec2(gl_FragCoord.xy), 0).r;
  if (gl_FragCoord.z < (seen - pc.size_depth.w) / pc.size_depth.z) discard;
  vec2 size = pc.size_depth.xy;
  vec2 mv = (clip_then.xy / clip_then.w - clip_now.xy / clip_now.w) * size * vec2(0.5, -0.5);
  motion = clamp(mv, -2.0 * size, 2.0 * size);
}
)";

struct MotionShader {
  uint64_t hash;
  int32_t world_constant;  // -1: none
};
// The parsed upscaler_motion_shaders.
const std::vector<MotionShader>& MotionShaders() {
  static std::string parsed;
  static std::vector<MotionShader> shaders;
  const std::string& list = REXCVAR_GET(upscaler_motion_shaders);
  if (list != parsed) {
    parsed = list;
    shaders.clear();
    for (size_t at = 0; at < list.size();) {
      const size_t end = std::min(list.find(',', at), list.size());
      const std::string item = list.substr(at, end - at);
      const size_t colon = item.find(':');
      MotionShader shader;
      shader.hash = std::strtoull(item.c_str(), nullptr, 16);
      shader.world_constant =
          colon == std::string::npos ? -1 : std::atoi(item.c_str() + colon + 1);
      if (shader.hash) {
        shaders.push_back(shader);
      }
      at = end + 1;
    }
  }
  return shaders;
}

float ModeRatio(const std::string& mode) {
  return mode == "native"              ? 1.0f
         : mode == "balanced"          ? 0.58f
         : mode == "performance"       ? 0.5f
         : mode == "ultra_performance" ? 1.0f / 3.0f
                                       : 2.0f / 3.0f;
}

// Colour, depth (0 far .. 1 near) and motion vectors (pixels, to where it was) from the scene's
// render targets.
const char kPrepare[] = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D src_color;
layout(set = 0, binding = 1) uniform sampler2D src_depth;
layout(set = 0, binding = 2) uniform writeonly image2D dst_color;
layout(set = 0, binding = 3, r32f) uniform writeonly image2D dst_depth;
layout(set = 0, binding = 4, rg16f) uniform writeonly image2D dst_motion;
layout(push_constant) uniform P {
  mat4 to_previous;   // this frame's clip space -> the last one's
  vec4 size_jitter;
  vec4 depth;         // host depth -> clip z / w: x * d + y; z: linear colour
  ivec4 part;         // where the render targets' part of the scene starts and ends
} pc;
void main() {
  ivec2 from = ivec2(gl_GlobalInvocationID.xy), p = from + pc.part.xy;
  vec2 size = pc.size_jitter.xy;
  if (p.x >= pc.part.z || p.y >= pc.part.w) return;
  vec4 c = texelFetch(src_color, from, 0);
  if (pc.depth.z != 0.0)
    c.rgb = mix(c.rgb / 12.92, pow((c.rgb + 0.055) / 1.055, vec3(2.4)), greaterThan(c.rgb, vec3(0.04045)));
  imageStore(dst_color, p, c);
  float z = texelFetch(src_depth, from, 0).r * pc.depth.x + pc.depth.y;
  imageStore(dst_depth, p, vec4(clamp(1.0 - z, 0.0, 1.0)));
  // The scene was drawn moved by the jitter: where it really projects.
  vec2 ndc = ((vec2(p) + 0.5 - pc.size_jitter.zw) / size) * vec2(2.0, -2.0) + vec2(-1.0, 1.0);
  vec4 then = pc.to_previous * vec4(ndc, z, 1.0);
  vec2 mv = vec2(0.0);
  if (then.w > 1e-6) mv = (then.xy / then.w - ndc) * size * vec2(0.5, -0.5);
  imageStore(dst_motion, p, vec4(clamp(mv, -2.0 * size, 2.0 * size), 0.0, 0.0));
}
)";

const char kFullScreenVs[] = R"(#version 450
void main() {
  gl_Position = vec4(vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2) * 2.0 - 1.0, 0.0, 1.0);
}
)";
// The picture for the whole render target, and the depth stretched over it. (Drawn: a copy from a
// buffer into a depth image takes over a millisecond at 4K on NVIDIA.)
const char kComposeFs[] = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D upscaled;
layout(set = 0, binding = 1) uniform sampler2D src_color;
layout(set = 0, binding = 2) uniform sampler2D src_depth;
layout(set = 0, binding = 3) uniform sampler2D motion;
layout(location = 0) out vec4 dst_color;
layout(push_constant) uniform P {
  vec4 size;      // output, input
  vec4 jitter;    // xy, z: linear colour, w: sharpness
  ivec4 mode;     // x: debug view, y: upscaled, z: the source image's width, w: its height
  vec4 depth;     // host depth -> clip z / w: x * d + y; zw: where the drawn part starts
} pc;
vec3 encode(vec3 c) {
  c = max(c, vec3(0.0));
  if (pc.jitter.z == 0.0) return c;
  return mix(12.92 * c, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));
}
vec3 fetch(ivec2 p) {
  return encode(texelFetch(upscaled, clamp(p, ivec2(0), ivec2(pc.size.xy) - 1), 0).rgb);
}
void main() {
  ivec2 p = ivec2(gl_FragCoord.xy + pc.depth.zw);
  // The same place in the input, jitter taken out; kept inside the part that was drawn.
  vec2 source = (vec2(p) + 0.5) * pc.size.zw / pc.size.xy + pc.jitter.xy;
  vec2 uv = clamp(source, vec2(0.5), pc.size.zw - 0.5) / vec2(pc.mode.zw);
  ivec2 nearest = ivec2(clamp(source, vec2(0.0), pc.size.zw - 1.0));
  vec4 plain = texture(src_color, uv);
  vec3 c = encode(plain.rgb);
  if (pc.mode.y != 0) {
    c = fetch(p);
    if (pc.jitter.w > 0.0) {
      // Contrast adaptive sharpening (after AMD's RCAS).
      vec3 n = fetch(p + ivec2(0, -1)), s = fetch(p + ivec2(0, 1)),
           w = fetch(p + ivec2(-1, 0)), e = fetch(p + ivec2(1, 0));
      vec3 lo = min(min(n, s), min(w, e)), hi = max(max(n, s), max(w, e));
      vec3 hit_lo = min(lo, c) / max(4.0 * max(hi, c), vec3(1e-4));
      vec3 hit_hi = (1.0 - max(hi, c)) / min(4.0 * min(lo, c) - 4.0, vec3(-1e-4));
      vec3 lobe3 = max(-hit_lo, hit_hi);
      float lobe = clamp(max(lobe3.r, max(lobe3.g, lobe3.b)), -0.1875, 0.0) * pc.jitter.w;
      c = (c + lobe * (n + s + w + e)) / (1.0 + 4.0 * lobe);
    }
  }
  float d = clamp((1.0 - texelFetch(src_depth, nearest, 0).r - pc.depth.y) / pc.depth.x, 0.0, 1.0);
  if (pc.mode.x == 1) {
    c = vec3(vec2(0.5) + texelFetch(motion, nearest, 0).rg / 32.0, 0.5);
  } else if (pc.mode.x == 2) {
    c = vec3(sqrt(d));
  }
  dst_color = vec4(c, plain.a);
  gl_FragDepth = d;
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

  bool broken = false;  // set-up failed: never again until the context is rebuilt
  VkSampler nearest = VK_NULL_HANDLE, linear = VK_NULL_HANDLE;
  Pass prepare, compose, mesh_motion;  // compute, graphics, graphics (or none)
  VkFormat compose_format = VK_FORMAT_UNDEFINED;
  Image color, depth, motion, output;

  // This frame.
  enum class Scene { kWaiting, kOpen, kBetweenParts, kDone };
  uint64_t frame = UINT64_MAX;
  Scene scene = Scene::kDone;
  sdk::Kind kind = sdk::Kind::kOff;
  uint32_t surface_info = 0, depth_info = 0, color_info = 0;
  float ratio = 1.0f;
  uint32_t full_w = 0, full_h = 0;  // the scene's size at full resolution, host pixels
  uint32_t in_w = 0, in_h = 0;      // the size it's drawn at
  Matrix vp{};
  bool have_depth_mapping = false;
  float z_mul = 1.0f, z_add = 0.0f;  // host depth -> clip z / w
  float jitter[2] = {};
  VkFormat depth_format = VK_FORMAT_UNDEFINED;
  VulkanRenderTargetCache::HostTargetHandle color_target = nullptr, depth_target = nullptr;
  uint32_t scene_draws = 0;
  // The part of the scene that the render targets hold (the whole one if it fits in the EDRAM).
  struct Part {
    uint32_t x = 0, y = 0, right = 0, bottom = 0;              // full resolution, host pixels
    uint32_t in_x = 0, in_y = 0, in_right = 0, in_bottom = 0;  // the same as drawn
  };
  Part part;
  bool in_parts = false;
  std::vector<Part> parts;  // collected
  // The parts' resolves, held back until the whole scene is upscaled: the registers of each.
  struct HeldResolve {
    size_t part;
    std::vector<uint32_t> registers;
  };
  std::vector<HeldResolve> held;
  size_t held_count = 0;  // (the entries' memory is kept)
  Matrix to_previous{};
  bool reset = true;
  bool linear_color = false;
  // The scene's moving objects.
  struct MotionDraw {
    VkBuffer index_buffer;
    VkDeviceSize index_offset;
    VkIndexType index_type;
    uint32_t index_count;
    uint32_t index_endian, index_base;
    uint32_t vertex_endian, stride;          // dwords
    uint32_t address, address_then;          // dwords
    uint32_t vertex_dwords;
    bool has_world;
    Matrix world, world_then;
  };
  std::vector<MotionDraw> motion_draws;
  // What was drawn, to find it again in the next frame: by shader, indices and occurrence.
  struct Drawn {
    uint32_t address;
    Matrix world;
  };
  std::unordered_map<uint64_t, Drawn> drawn, drawn_then;
  std::unordered_map<uint64_t, uint32_t> occurrences;

  // The last upscaled frame.
  bool history = false;
  uint64_t history_frame = 0;
  Matrix previous_vp{};
  uint32_t previous_in_w = 0, previous_in_h = 0;
  uint32_t jitter_index = 0;
  std::chrono::steady_clock::time_point previous_time{};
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

// The part of the screen the render targets are for, in guest pixels: the window scissor, if the
// window offset moves its corner to theirs.
bool VulkanCommandProcessor::UpscalerReadPart(uint32_t guest_w, uint32_t guest_h) {
  Upscaler& u = *upscaler_;
  const RegisterFile& regs = *register_file_;
  const auto offset = regs.Get<reg::PA_SC_WINDOW_OFFSET>();
  const auto tl = regs.Get<reg::PA_SC_WINDOW_SCISSOR_TL>();
  const auto br = regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  const uint32_t x = tl.tl_x, y = tl.tl_y;
  const uint32_t right = std::min(uint32_t(br.br_x), guest_w);
  const uint32_t bottom = std::min(uint32_t(br.br_y), guest_h);
  if (int32_t(x) != -int32_t(offset.window_x_offset) ||
      int32_t(y) != -int32_t(offset.window_y_offset) || right <= x || bottom <= y ||
      right - x > regs.Get<reg::RB_SURFACE_INFO>().surface_pitch) {
    return false;
  }
  const uint32_t scale_x = texture_cache_->draw_resolution_scale_x();
  const uint32_t scale_y = texture_cache_->draw_resolution_scale_y();
  // Rounded up: a pixel belongs to the part its left / top edge is in.
  auto input = [](uint32_t at, uint32_t full, uint32_t in) {
    return uint32_t((uint64_t(at) * in + full - 1) / full);
  };
  Upscaler::Part& p = u.part;
  p.x = x * scale_x;
  p.y = y * scale_y;
  p.right = right * scale_x;
  p.bottom = bottom * scale_y;
  p.in_x = input(p.x, u.full_w, u.in_w);
  p.in_y = input(p.y, u.full_h, u.in_h);
  p.in_right = input(p.right, u.full_w, u.in_w);
  p.in_bottom = input(p.bottom, u.full_h, u.in_h);
  return true;
}

void VulkanCommandProcessor::UpscalerOnDraw(reg::RB_DEPTHCONTROL depth_control,
                                            uint32_t normalized_color_mask) {
  upscaler_scene_draw_ = false;
  texture_cache_->SetSamplerMipBias(0.0f);
  if (!upscaler_ || upscaler_->frame != frame_current_) {
    // A new frame.
    const sdk::Kind kind =
        REXCVAR_GET(upscaler_vp_constant) >= 0 &&
                render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets
            ? sdk::ParseKind(REXCVAR_GET(upscaler))
            : sdk::Kind::kOff;
    if (kind == sdk::Kind::kOff) {
      if (upscaler_) {
        upscaler_->frame = frame_current_;
        upscaler_->scene = Upscaler::Scene::kDone;
        upscaler_->history = false;
      }
      return;
    }
    if (!upscaler_) {
      upscaler_.reset(new Upscaler());
    }
    Upscaler& u = *upscaler_;
    u.frame = frame_current_;
    u.kind = kind;
    u.scene = !u.broken && sdk::GetState(kind) == sdk::State::kAvailable
                  ? Upscaler::Scene::kWaiting
                  : Upscaler::Scene::kDone;
  }
  Upscaler& u = *upscaler_;
  if (u.scene == Upscaler::Scene::kDone) {
    return;
  }
  if (!normalized_color_mask && !depth_control.z_enable && !depth_control.stencil_enable) {
    return;  // draws nothing (memory export)
  }

  const RegisterFile& regs = *register_file_;
  const auto surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  const auto depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  const auto color_info = regs.Get<reg::RB_COLOR_INFO>();
  const bool tests_depth =
      depth_control.z_enable && depth_control.zfunc != xenos::CompareFunction::kAlways;

  const bool same_targets = surface_info.value == u.surface_info &&
                            depth_info.value == u.depth_info &&
                            (!normalized_color_mask || color_info.value == u.color_info);
  if (u.scene == Upscaler::Scene::kOpen) {
    // (one part of several is all scene until its resolve)
    if (same_targets && (tests_depth || u.in_parts)) {
      upscaler_scene_draw_ = true;
      u.scene_draws += u.parts.empty();
      texture_cache_->SetSamplerMipBias(std::log2(u.ratio) - 0.5f);
    } else {
      UpscalerFinishScene();
    }
    return;
  }
  if (u.scene == Upscaler::Scene::kBetweenParts) {
    if (!same_targets) {
      UpscalerFinishScene();  // the other parts don't come
    } else if (tests_depth && depth_control.z_write_enable && (normalized_color_mask & 0b1111) &&
               UpscalerReadPart(u.full_w / texture_cache_->draw_resolution_scale_x(),
                                u.full_h / texture_cache_->draw_resolution_scale_y())) {
      u.scene = Upscaler::Scene::kOpen;
      upscaler_scene_draw_ = true;
      texture_cache_->SetSamplerMipBias(std::log2(u.ratio) - 0.5f);
    }
    return;  // (else the clear before the next part)
  }

  // Does the scene start here?
  if (!tests_depth || !depth_control.z_write_enable || !(normalized_color_mask & 0b1111) ||
      surface_info.msaa_samples != xenos::MsaaSamples::k1X) {
    return;
  }
  float scale_x, scale_y;
  std::memcpy(&scale_x, &regs.values[XE_GPU_REG_PA_CL_VPORT_XSCALE], 4);
  std::memcpy(&scale_y, &regs.values[XE_GPU_REG_PA_CL_VPORT_YSCALE], 4);
  const uint32_t guest_w = uint32_t(std::lround(std::fabs(scale_x) * 2.0f));
  const uint32_t guest_h = uint32_t(std::lround(std::fabs(scale_y) * 2.0f));
  if (guest_w < 640 || guest_h < 400) {
    return;
  }
  Matrix vp, inverse;
  if (!ReadMatrix(regs, REXCVAR_GET(upscaler_vp_constant), vp) || !Invert(vp, inverse)) {
    return;
  }
  // Perspective: clip w comes from the position.
  if (std::fabs(vp[3]) + std::fabs(vp[7]) + std::fabs(vp[11]) < 0.1) {
    return;
  }
  u.full_w = guest_w * texture_cache_->draw_resolution_scale_x();
  u.full_h = guest_h * texture_cache_->draw_resolution_scale_y();
  u.ratio = ModeRatio(REXCVAR_GET(upscaler_mode));
  u.in_w = std::max(1u, uint32_t(std::lround(float(u.full_w) * u.ratio)));
  u.in_h = std::max(1u, uint32_t(std::lround(float(u.full_h) * u.ratio)));
  u.in_parts = guest_w > surface_info.surface_pitch;
  if (!u.in_parts) {
    u.part = {0, 0, u.full_w, u.full_h, 0, 0, u.in_w, u.in_h};
  } else if (!UpscalerReadPart(guest_w, guest_h) || u.part.x || u.part.y) {
    return;
  }
  u.parts.clear();
  u.held_count = 0;
  u.scene = Upscaler::Scene::kOpen;
  u.surface_info = surface_info.value;
  u.depth_info = depth_info.value;
  u.color_info = color_info.value;
  u.vp = vp;
  u.color_target = u.depth_target = nullptr;
  u.scene_draws = 1;
  u.motion_draws.clear();
  u.occurrences.clear();
  u.drawn_then.swap(u.drawn);
  u.drawn.clear();
  if (u.history_frame + 1 != frame_current_) {
    u.drawn_then.clear();
  }
  u.have_depth_mapping = false;
  // This frame's jitter: Halton 2, 3, as many places as an output pixel needs (8 per input pixel).
  const uint32_t phases =
      std::max(8u, uint32_t(std::lround(8.0f / (u.ratio * u.ratio))));
  u.jitter_index = (u.jitter_index + 1) % phases;
  if (REXCVAR_GET(upscaler_jitter)) {
    u.jitter[0] = Halton(u.jitter_index + 1, 2) - 0.5f;
    u.jitter[1] = Halton(u.jitter_index + 1, 3) - 0.5f;
  } else {
    u.jitter[0] = u.jitter[1] = 0.0f;
  }
  upscaler_scene_draw_ = true;
  texture_cache_->SetSamplerMipBias(std::log2(u.ratio) - 0.5f);
}

void VulkanCommandProcessor::UpscalerOnTargets() {
  if (!upscaler_scene_draw_) {
    return;
  }
  Upscaler& u = *upscaler_;
  if (auto target = render_target_cache_->GetLastUpdateHostTarget(0)) {
    u.depth_target = target;
  }
  if (auto target = render_target_cache_->GetLastUpdateHostTarget(1)) {
    u.color_target = target;
  }
}

void VulkanCommandProcessor::UpscalerOnMesh(const Shader& vertex_shader, uint32_t guest_indices,
                                            uint32_t guest_index_count, bool triangle_list,
                                            xenos::Endian index_endian, VkBuffer index_buffer,
                                            VkDeviceSize index_offset, VkIndexType index_type,
                                            uint32_t index_count) {
  // (each part draws all of them: once is enough)
  if (!upscaler_scene_draw_ || !upscaler_->parts.empty() || !triangle_list || !GetVulkanDevice()->properties().dynamicRendering) {
    return;
  }
  const MotionShader* motion_shader = nullptr;
  for (const MotionShader& shader : MotionShaders()) {
    if (shader.hash == vertex_shader.ucode_data_hash()) {
      motion_shader = &shader;
    }
  }
  if (!motion_shader || vertex_shader.vertex_bindings().empty()) {
    return;
  }
  Upscaler& u = *upscaler_;
  const RegisterFile& regs = *register_file_;
  const Shader::VertexBinding& binding = vertex_shader.vertex_bindings()[0];
  const xenos::xe_gpu_vertex_fetch_t fetch = regs.GetVertexFetch(binding.fetch_constant);
  Upscaler::MotionDraw draw = {};
  draw.address = fetch.address & 0x7FFFFFF;
  if (draw.address + uint32_t(fetch.size) > SharedMemory::kBufferSize / 4 ||
      fetch.size < binding.stride_words || binding.stride_words < 3) {
    return;
  }
  draw.has_world = motion_shader->world_constant >= 0;
  if (draw.has_world && !ReadMatrix(regs, motion_shader->world_constant, draw.world)) {
    return;
  }
  uint64_t key = motion_shader->hash ^ (uint64_t(guest_indices) << 20) ^ guest_index_count;
  key += uint64_t(u.occurrences[key]++) * 0x9E3779B97F4A7C15ull;
  u.drawn[key] = {draw.address, draw.world};
  const auto then = u.drawn_then.find(key);
  if (then == u.drawn_then.end()) {
    return;  // new: moves with the camera only, for one frame
  }
  // (an object with a matrix has the same vertices in both frames)
  draw.address_then = draw.has_world ? draw.address : then->second.address;
  draw.world_then = then->second.world;
  draw.index_buffer = index_buffer;
  draw.index_offset = index_offset;
  draw.index_type = index_type;
  draw.index_count = index_count;
  draw.index_endian = uint32_t(index_endian);
  draw.index_base = regs.values[XE_GPU_REG_VGT_INDX_OFFSET];
  draw.vertex_endian = uint32_t(fetch.endian);
  draw.stride = binding.stride_words;
  draw.vertex_dwords = fetch.size;
  u.motion_draws.push_back(draw);
}

void VulkanCommandProcessor::UpscalerOnViewport(const draw_util::ViewportInfo& viewport_info,
                                                VkViewport& viewport, VkRect2D& scissor) {
  if (!upscaler_scene_draw_) {
    return;
  }
  Upscaler& u = *upscaler_;
  if (!u.have_depth_mapping && viewport.maxDepth != viewport.minDepth &&
      viewport_info.ndc_scale[2] != 0.0f) {
    // depth = min + (clip z / w * scale + offset) * (max - min)
    const float range = viewport.maxDepth - viewport.minDepth;
    u.z_mul = 1.0f / (range * viewport_info.ndc_scale[2]);
    u.z_add = (-viewport.minDepth / range - viewport_info.ndc_offset[2]) / viewport_info.ndc_scale[2];
    u.have_depth_mapping = true;
  }
  const float scale_x = float(u.in_w) / float(u.full_w), scale_y = float(u.in_h) / float(u.full_h);
  // (a part starts at a whole pixel of the input)
  viewport.x = viewport.x * scale_x + u.jitter[0] + (float(u.part.x) * scale_x - float(u.part.in_x));
  viewport.y = viewport.y * scale_y + u.jitter[1] + (float(u.part.y) * scale_y - float(u.part.in_y));
  viewport.width *= scale_x;
  viewport.height *= scale_y;
  const int32_t left = int32_t(std::floor(float(scissor.offset.x) * scale_x));
  const int32_t top = int32_t(std::floor(float(scissor.offset.y) * scale_y));
  const int32_t right =
      int32_t(std::ceil(float(scissor.offset.x + int32_t(scissor.extent.width)) * scale_x));
  const int32_t bottom =
      int32_t(std::ceil(float(scissor.offset.y + int32_t(scissor.extent.height)) * scale_y));
  scissor.offset = {left, top};
  scissor.extent = {uint32_t(std::max(right - left, 0)), uint32_t(std::max(bottom - top, 0))};
}

void VulkanCommandProcessor::UpscalerEndFrame() {
  if (upscaler_ && upscaler_->frame == frame_current_ &&
      (upscaler_->scene == Upscaler::Scene::kOpen ||
       upscaler_->scene == Upscaler::Scene::kBetweenParts)) {
    UpscalerFinishScene();
  }
}

bool VulkanCommandProcessor::UpscalerOnResolve() {
  if (!upscaler_ || upscaler_->frame != frame_current_) {
    return false;
  }
  Upscaler& u = *upscaler_;
  if (u.scene == Upscaler::Scene::kOpen) {
    if (u.part.right >= u.full_w && u.part.bottom >= u.full_h) {
      UpscalerFinishScene();
      return false;
    }
    if (!UpscalerCollectPart()) {
      return false;
    }
    u.scene = Upscaler::Scene::kBetweenParts;
  } else if (u.scene != Upscaler::Scene::kBetweenParts) {
    return false;
  }
  // Held back until the whole scene is there.
  if (u.held.size() == u.held_count) {
    u.held.emplace_back();
  }
  Upscaler::HeldResolve& held = u.held[u.held_count++];
  held.part = u.parts.size() - 1;
  held.registers.assign(std::begin(register_file_->values), std::end(register_file_->values));
  return true;
}

namespace {

struct GraphicsPassInfo {
  const char* vertex_shader;
  const char* fragment_shader;
  std::vector<VkDescriptorType> descriptors;
  uint32_t push_size;
  VkFormat color_format;
  VkFormat depth_format;
  VkColorComponentFlags color_mask;
};

// The layouts and the pipeline, for dynamic rendering, one sample, triangles without vertex buffers.
template <typename CompileFunction>
bool MakeGraphicsPass(const ui::vulkan::VulkanDevice* vulkan_device, CompileFunction&& compile,
                      const GraphicsPassInfo& wanted,
                      VkDescriptorSetLayout& set_layout, VkPipelineLayout& layout,
                      VkPipeline& pipeline) {
  const auto& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();
  std::vector<VkDescriptorSetLayoutBinding> bindings;
  for (VkDescriptorType type : wanted.descriptors) {
    bindings.push_back({uint32_t(bindings.size()), type, 1,
                        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
  }
  VkDescriptorSetLayoutCreateInfo set_info = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
  set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
  set_info.bindingCount = uint32_t(bindings.size());
  set_info.pBindings = bindings.data();
  const VkPushConstantRange push = {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                                    wanted.push_size};
  VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &set_layout;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &push;
  VkPhysicalDeviceProperties properties = {};
  vulkan_device->vulkan_instance()->functions().vkGetPhysicalDeviceProperties(
      vulkan_device->physical_device(), &properties);
  if (properties.limits.maxPushConstantsSize < push.size ||
      dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout) != VK_SUCCESS ||
      dfn.vkCreatePipelineLayout(device, &layout_info, nullptr, &layout) != VK_SUCCESS) {
    return false;
  }
  VkPipelineShaderStageCreateInfo stages[2] = {};
  bool compiled = true;
  for (int i = 0; i < 2; ++i) {
    const VkShaderStageFlagBits stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
    std::vector<uint32_t> spirv;
    std::string error;
    stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[i].stage = stage;
    stages[i].pName = "main";
    if (!compile(stage, i ? wanted.fragment_shader : wanted.vertex_shader, spirv, error)) {
      REXGPU_ERROR("Upscaler: shader compilation failed: {}", error);
      compiled = false;
      continue;
    }
    stages[i].module = ui::vulkan::util::CreateShaderModule(vulkan_device, spirv.data(),
                                                            sizeof(uint32_t) * spirv.size());
    compiled &= stages[i].module != VK_NULL_HANDLE;
  }
  const VkPipelineVertexInputStateCreateInfo vertex_input = {
      VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
  VkPipelineInputAssemblyStateCreateInfo assembly = {
      VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
  assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
  VkPipelineViewportStateCreateInfo viewport = {
      VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
  viewport.viewportCount = 1;
  viewport.scissorCount = 1;
  VkPipelineRasterizationStateCreateInfo raster = {
      VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
  raster.polygonMode = VK_POLYGON_MODE_FILL;
  raster.cullMode = VK_CULL_MODE_NONE;
  raster.lineWidth = 1.0f;
  VkPipelineMultisampleStateCreateInfo multisample = {
      VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
  multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  VkPipelineDepthStencilStateCreateInfo depth = {
      VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
  depth.depthTestEnable = depth.depthWriteEnable =
      wanted.depth_format != VK_FORMAT_UNDEFINED ? VK_TRUE : VK_FALSE;
  depth.depthCompareOp = VK_COMPARE_OP_ALWAYS;
  VkPipelineColorBlendAttachmentState attachment = {};
  attachment.colorWriteMask = wanted.color_mask;
  VkPipelineColorBlendStateCreateInfo blend = {
      VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
  blend.attachmentCount = 1;
  blend.pAttachments = &attachment;
  const VkDynamicState dynamic_states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
  VkPipelineDynamicStateCreateInfo dynamic = {
      VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
  dynamic.dynamicStateCount = 2;
  dynamic.pDynamicStates = dynamic_states;
  VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
  rendering.colorAttachmentCount = 1;
  rendering.pColorAttachmentFormats = &wanted.color_format;
  rendering.depthAttachmentFormat = wanted.depth_format;
  VkGraphicsPipelineCreateInfo info = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
  info.pNext = &rendering;
  info.stageCount = 2;
  info.pStages = stages;
  info.pVertexInputState = &vertex_input;
  info.pInputAssemblyState = &assembly;
  info.pViewportState = &viewport;
  info.pRasterizationState = &raster;
  info.pMultisampleState = &multisample;
  info.pDepthStencilState = &depth;
  info.pColorBlendState = &blend;
  info.pDynamicState = &dynamic;
  info.layout = layout;
  if (compiled) {
    dfn.vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline);
  }
  for (VkPipelineShaderStageCreateInfo& stage : stages) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device, stage.module);
  }
  return pipeline != VK_NULL_HANDLE;
}

}  // namespace

bool VulkanCommandProcessor::UpscalerMakeMotionPipeline() {
  // (the depth bias in the shader is for depth that grows towards the camera)
  Upscaler::Pass& pass = upscaler_->mesh_motion;
  auto compile = [this](VkShaderStageFlagBits stage, const char* source,
                        std::vector<uint32_t>& spirv, std::string& error) {
    return CompileGlslToSpirv(stage, source, spirv, error);
  };
  return upscaler_->z_mul < 0.0f &&
         MakeGraphicsPass(GetVulkanDevice(), compile,
                          {kMotionVs, kMotionFs,
                           {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER},
                           uint32_t(sizeof(float) * 44), VK_FORMAT_R16G16_SFLOAT,
                           VK_FORMAT_UNDEFINED,
                           VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT},
                          pass.set_layout, pass.layout, pass.pipeline);
}

bool VulkanCommandProcessor::UpscalerMakeResources(VkFormat color_format) {
  Upscaler& u = *upscaler_;
  const ui::vulkan::VulkanDevice* vulkan_device = GetVulkanDevice();
  const auto& dfn = vulkan_device->functions();
  const VkDevice device = vulkan_device->device();

  if (!u.nearest) {
    if (!vulkan_device->extensions().ext_KHR_push_descriptor ||
        !vulkan_device->properties().shaderStorageImageExtendedFormats ||
        !vulkan_device->properties().shaderStorageImageWriteWithoutFormat ||
        !vulkan_device->properties().dynamicRendering) {
      REXGPU_WARN("Upscaler: this graphics driver lacks what the upscalers' passes need");
      return false;
    }
    VkSamplerCreateInfo sampler_info = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.addressModeU = sampler_info.addressModeV = sampler_info.addressModeW =
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    dfn.vkCreateSampler(device, &sampler_info, nullptr, &u.nearest);
    sampler_info.magFilter = sampler_info.minFilter = VK_FILTER_LINEAR;
    dfn.vkCreateSampler(device, &sampler_info, nullptr, &u.linear);
    auto make_pass = [&](Upscaler::Pass& pass, const char* source,
                         std::initializer_list<VkDescriptorType> bindings, uint32_t push_size) {
      std::vector<VkDescriptorSetLayoutBinding> layout_bindings;
      for (VkDescriptorType type : bindings) {
        VkDescriptorSetLayoutBinding& b = layout_bindings.emplace_back();
        b = {};
        b.binding = uint32_t(layout_bindings.size() - 1);
        b.descriptorType = type;
        b.descriptorCount = 1;
        b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
      }
      VkDescriptorSetLayoutCreateInfo set_info = {
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      set_info.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
      set_info.bindingCount = uint32_t(layout_bindings.size());
      set_info.pBindings = layout_bindings.data();
      if (dfn.vkCreateDescriptorSetLayout(device, &set_info, nullptr, &pass.set_layout) !=
          VK_SUCCESS) {
        return false;
      }
      const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push_size};
      VkPipelineLayoutCreateInfo layout_info = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      layout_info.setLayoutCount = 1;
      layout_info.pSetLayouts = &pass.set_layout;
      layout_info.pushConstantRangeCount = 1;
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
    if (!make_pass(u.prepare, kPrepare, {kSampled, kSampled, kStorage, kStorage, kStorage}, 112)) {
      return false;
    }
    if (!UpscalerMakeMotionPipeline()) {
      REXGPU_WARN("Upscaler: no motion vectors for moving objects");
    }
  }
  if (u.compose_format != color_format) {
    if (u.compose.pipeline) {
      AwaitAllQueueOperationsCompletion();
      BeginSubmission(true);
    }
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, u.compose.pipeline);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, u.compose.layout);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                           u.compose.set_layout);
    auto compile = [this](VkShaderStageFlagBits stage, const char* source,
                          std::vector<uint32_t>& spirv, std::string& error) {
      return CompileGlslToSpirv(stage, source, spirv, error);
    };
    if (!MakeGraphicsPass(vulkan_device, compile,
                          {kFullScreenVs, kComposeFs,
                           std::vector<VkDescriptorType>(
                               4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER),
                           uint32_t(sizeof(float) * 16), color_format, u.depth_format,
                           VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT},
                          u.compose.set_layout, u.compose.layout, u.compose.pipeline)) {
      return false;
    }
    u.compose_format = color_format;
  }

  auto make_image = [&](Upscaler::Image& image, VkFormat format, VkImageUsageFlags usage) {
    const uint32_t w = u.full_w, h = u.full_h;
    if (image.image && image.width == w && image.height == h && image.format == format) {
      return true;
    }
    if (image.image) {
      // (a new size: rare, so simply wait)
      AwaitAllQueueOperationsCompletion();
      BeginSubmission(true);
      sdk::ReleaseContexts();
    }
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image.view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image.image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image.memory);
    VkImageCreateInfo info = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = format;
    info.extent = {w, h, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = usage;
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
                   VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
    });
    u.history = false;
    return true;
  };
  constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
  if (!make_image(u.color, VK_FORMAT_R16G16B16A16_SFLOAT, kUsage) ||
      !make_image(u.depth, VK_FORMAT_R32_SFLOAT, kUsage) ||
      !make_image(u.motion, VK_FORMAT_R16G16_SFLOAT,
                  kUsage | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ||
      !make_image(u.output, VK_FORMAT_R16G16B16A16_SFLOAT, kUsage)) {
    REXGPU_ERROR("Upscaler: images for {}x{} not made", u.full_w, u.full_h);
    return false;
  }
  return true;
}

void VulkanCommandProcessor::UpscalerStateLost() {
  // The callback and the upscaler's runtime bound pipelines and descriptors of their own.
  current_external_compute_pipeline_ = VK_NULL_HANDLE;
  current_external_graphics_pipeline_ = VK_NULL_HANDLE;
  current_guest_graphics_pipeline_ = VK_NULL_HANDLE;
  current_guest_graphics_pipeline_layout_ = nullptr;
  current_graphics_descriptor_sets_bound_up_to_date_ = 0;
  dynamic_viewport_update_needed_ = true;
  dynamic_scissor_update_needed_ = true;
}

// Where the scene's render targets are now (a resolve in between changes their layouts).
bool VulkanCommandProcessor::UpscalerTargets(void* color_view, void* depth_view) {
  Upscaler& u = *upscaler_;
  EndRenderPass();
  auto& color = *static_cast<VulkanRenderTargetCache::HostTargetView*>(color_view);
  auto& depth = *static_cast<VulkanRenderTargetCache::HostTargetView*>(depth_view);
  const uint32_t w = u.part.right - u.part.x, h = u.part.bottom - u.part.y;
  if (!u.color_target || !u.depth_target ||
      !render_target_cache_->GetHostTargetView(u.color_target, color) ||
      !render_target_cache_->GetHostTargetView(u.depth_target, depth) ||
      color.samples != VK_SAMPLE_COUNT_1_BIT || color.width < w || color.height < h ||
      depth.width < w || depth.height < h) {
    REXGPU_WARN("Upscaler: the scene's render targets can't be used ({}x{})", w, h);
    u.broken = true;
    u.scene = Upscaler::Scene::kDone;
    return false;
  }
  return true;
}

// The part of the scene in the render targets, into the upscaler's input. False: given up.
bool VulkanCommandProcessor::UpscalerCollectPart() {
  Upscaler& u = *upscaler_;
  VulkanRenderTargetCache::HostTargetView color_target, depth_target;
  if (!UpscalerTargets(&color_target, &depth_target)) {
    return false;
  }
  if (u.parts.empty()) {
    u.depth_format = depth_target.format;
    if (!UpscalerMakeResources(color_target.format)) {
      REXGPU_ERROR("Upscaler: off until the next start");
      u.broken = true;
      u.scene = Upscaler::Scene::kDone;
      return false;
    }
    u.linear_color = sdk::WantsLinearColor(u.kind);
    // The camera now and in the last frame.
    Matrix inverse;
    u.reset = !u.history || u.history_frame + 1 != frame_current_ || !Invert(u.vp, inverse) ||
                 u.previous_in_w != u.in_w || u.previous_in_h != u.in_h;
    Matrix& to_previous = u.to_previous;
    to_previous = {};
    to_previous[0] = to_previous[5] = to_previous[10] = to_previous[15] = 1.0;
    if (!u.reset) {
      to_previous = Multiply(inverse, u.previous_vp);
      // A cut to another camera: nothing of the last picture is where it was.
      int off = 0, points = 0;
      for (double x : {-0.6, 0.0, 0.6}) {
        for (double y : {-0.6, 0.0, 0.6}) {
          const double z = 0.95;
          double v[4];
          for (int c = 0; c < 4; ++c) {
            v[c] = x * to_previous[c] + y * to_previous[4 + c] + z * to_previous[8 + c] +
                   to_previous[12 + c];
          }
          ++points;
          off += v[3] <= 0.0 || std::fabs(v[0] / v[3] - x) > 0.7 || std::fabs(v[1] / v[3] - y) > 0.7;
        }
      }
      u.reset = off * 2 > points;
    }
  }
  SubmitBarriers(true);

  struct PrepareConstants {
    float to_previous[16];
    float size_jitter[4];
    float depth[4];
    int32_t part[4];
  } prepare_constants;
  for (int i = 0; i < 16; ++i) {
    prepare_constants.to_previous[i] = float(u.to_previous[i]);
  }
  prepare_constants.size_jitter[0] = float(u.in_w);
  prepare_constants.size_jitter[1] = float(u.in_h);
  prepare_constants.size_jitter[2] = u.jitter[0];
  prepare_constants.size_jitter[3] = u.jitter[1];
  prepare_constants.depth[0] = u.z_mul;
  prepare_constants.depth[1] = u.z_add;
  prepare_constants.depth[2] = u.linear_color ? 1.0f : 0.0f;
  prepare_constants.depth[3] = 0.0f;
  const Upscaler::Part part = u.part;
  const int32_t part_constants[] = {int32_t(part.in_x), int32_t(part.in_y), int32_t(part.in_right),
                                    int32_t(part.in_bottom)};
  std::copy(std::begin(part_constants), std::end(part_constants), prepare_constants.part);
  const ui::vulkan::VulkanDevice::Functions& dfn = GetVulkanDevice()->functions();
  const Upscaler::Pass prepare = u.prepare;
  const Upscaler::Image color = u.color, depth = u.depth, motion = u.motion;
  const VkSampler nearest = u.nearest, linear = u.linear;
  deferred_command_buffer_.CmdCallback([=, &dfn](VkCommandBuffer cb) {
    const VkImageAspectFlags depth_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    ImageBarrier(dfn, cb, color_target.image, VK_IMAGE_ASPECT_COLOR_BIT, color_target.layout,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, color_target.stage_mask,
                 color_target.access_mask, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
    ImageBarrier(dfn, cb, depth_target.image, depth_aspects, depth_target.layout,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depth_target.stage_mask,
                 depth_target.access_mask, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                 VK_ACCESS_SHADER_READ_BIT);
    const VkDescriptorImageInfo target_color = {linear, color_target.view,
                                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo target_depth = {nearest, depth_target.view,
                                                VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    {
      const VkDescriptorImageInfo c = {VK_NULL_HANDLE, color.view, VK_IMAGE_LAYOUT_GENERAL};
      const VkDescriptorImageInfo d = {VK_NULL_HANDLE, depth.view, VK_IMAGE_LAYOUT_GENERAL};
      const VkDescriptorImageInfo v = {VK_NULL_HANDLE, motion.view, VK_IMAGE_LAYOUT_GENERAL};
      const VkWriteDescriptorSet writes[] = {
          ImageWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &target_color),
          ImageWrite(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &target_depth),
          ImageWrite(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &c),
          ImageWrite(3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &d),
          ImageWrite(4, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &v)};
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prepare.layout, 0,
                                    uint32_t(std::size(writes)), writes);
      dfn.vkCmdPushConstants(cb, prepare.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                             sizeof(prepare_constants), &prepare_constants);
      dfn.vkCmdDispatch(cb, (part.in_right - part.in_x + 7) / 8,
                        (part.in_bottom - part.in_y + 7) / 8, 1);
    }
    FullBarrier(dfn, cb);
    ImageBarrier(dfn, cb, color_target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, color_target.layout,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                 color_target.stage_mask ? color_target.stage_mask
                                         : VkPipelineStageFlags(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT),
                 color_target.access_mask);
    ImageBarrier(dfn, cb, depth_target.image, depth_aspects,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, depth_target.layout,
                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                 depth_target.stage_mask ? depth_target.stage_mask
                                         : VkPipelineStageFlags(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT),
                 depth_target.access_mask);
  });
  UpscalerStateLost();
  u.parts.push_back(u.part);
  return true;
}

// The upscaled picture (or the input stretched) over the part of the scene in the render targets.
void VulkanCommandProcessor::UpscalerComposePart(bool upscaled) {
  Upscaler& u = *upscaler_;
  VulkanRenderTargetCache::HostTargetView color_target, depth_target;
  if (!UpscalerTargets(&color_target, &depth_target)) {
    return;
  }
  SubmitBarriers(true);
  struct ComposeConstants {
    float size[4];
    float jitter[4];
    int32_t mode[4];
    float depth[4];
  } compose_constants = {
      {float(u.full_w), float(u.full_h), float(u.in_w), float(u.in_h)},
      {u.jitter[0], u.jitter[1], u.linear_color ? 1.0f : 0.0f,
       float(std::clamp(REXCVAR_GET(upscaler_sharpness), 0.0, 1.0))},
      {REXCVAR_GET(upscaler_debug_view), upscaled ? 1 : 0, int32_t(u.color.width), int32_t(u.color.height)},
      {u.z_mul, u.z_add, float(u.part.x), float(u.part.y)}};
  const ui::vulkan::VulkanDevice::Functions& dfn = GetVulkanDevice()->functions();
  const Upscaler::Pass compose = u.compose;
  const Upscaler::Image color = u.color, depth = u.depth, motion = u.motion, output = u.output;
  const VkSampler nearest = u.nearest, linear = u.linear;
  const VkExtent2D extent = {u.part.right - u.part.x, u.part.bottom - u.part.y};
  deferred_command_buffer_.CmdCallback([=, &dfn](VkCommandBuffer cb) {
    const VkImageAspectFlags depth_aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    // The result over the game's render targets.
    constexpr VkPipelineStageFlags kDepthStages =
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    ImageBarrier(dfn, cb, color_target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 color_target.layout, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                 color_target.stage_mask, color_target.access_mask,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
    ImageBarrier(dfn, cb, depth_target.image, depth_aspects,
                 depth_target.layout, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                 depth_target.stage_mask, depth_target.access_mask, kDepthStages,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                     VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    {
      VkRenderingAttachmentInfo color_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      color_attachment.imageView = color_target.view;
      color_attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      color_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      color_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      VkRenderingAttachmentInfo depth_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      depth_attachment.imageView = depth_target.view;
      depth_attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
      depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      VkRenderingInfo rendering = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      rendering.renderArea.extent = extent;
      rendering.layerCount = 1;
      rendering.colorAttachmentCount = 1;
      rendering.pColorAttachments = &color_attachment;
      rendering.pDepthAttachment = &depth_attachment;
      dfn.vkCmdBeginRendering(cb, &rendering);
      const VkViewport viewport = {0.0f, 0.0f, float(extent.width), float(extent.height), 0.0f, 1.0f};
      dfn.vkCmdSetViewport(cb, 0, 1, &viewport);
      dfn.vkCmdSetScissor(cb, 0, 1, &rendering.renderArea);
      const VkDescriptorImageInfo images[] = {
          {nearest, output.view, VK_IMAGE_LAYOUT_GENERAL},
          {linear, color.view, VK_IMAGE_LAYOUT_GENERAL},
          {nearest, depth.view, VK_IMAGE_LAYOUT_GENERAL},
          {nearest, motion.view, VK_IMAGE_LAYOUT_GENERAL}};
      VkWriteDescriptorSet writes[std::size(images)];
      for (uint32_t i = 0; i < std::size(images); ++i) {
        writes[i] = ImageWrite(i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[i]);
      }
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, compose.pipeline);
      dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, compose.layout, 0,
                                    uint32_t(std::size(writes)), writes);
      dfn.vkCmdPushConstants(cb, compose.layout,
                             VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                             sizeof(compose_constants), &compose_constants);
      dfn.vkCmdDraw(cb, 3, 1, 0, 0);
      dfn.vkCmdEndRendering(cb);
    }
    ImageBarrier(dfn, cb, color_target.image, VK_IMAGE_ASPECT_COLOR_BIT,
                 VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, color_target.layout,
                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                 color_target.stage_mask ? color_target.stage_mask
                                         : VkPipelineStageFlags(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT),
                 color_target.access_mask);
    ImageBarrier(dfn, cb, depth_target.image, depth_aspects,
                 VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, depth_target.layout, kDepthStages,
                 VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                 depth_target.stage_mask ? depth_target.stage_mask
                                         : VkPipelineStageFlags(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT),
                 depth_target.access_mask);
  });
  UpscalerStateLost();
}

void VulkanCommandProcessor::UpscalerFinishScene() {
  Upscaler& u = *upscaler_;
  if (u.scene == Upscaler::Scene::kOpen && !UpscalerCollectPart()) {
    return;
  }
  u.scene = Upscaler::Scene::kDone;
  // (a scene whose last part never came is only stretched)
  const bool whole = u.parts.back().right >= u.full_w && u.parts.back().bottom >= u.full_h;
  const bool upscaled = whole && UpscalerUpscale();
  // Each earlier part back into the render targets, and its resolves; then the last one, whose own
  // resolves follow.
  for (size_t i = 0; i < u.parts.size() && !u.broken; ++i) {
    u.part = u.parts[i];
    UpscalerComposePart(upscaled);
    for (size_t j = 0; j < u.held_count; ++j) {
      if (u.held[j].part == i) {
        // (a resolve only reads the registers)
        std::vector<uint32_t>& registers = u.held[j].registers;
        std::swap_ranges(registers.begin(), registers.end(), register_file_->values);
        IssueCopyNow();
        std::swap_ranges(registers.begin(), registers.end(), register_file_->values);
      }
    }
  }
  u.held_count = 0;
  u.history = upscaled;
  u.history_frame = frame_current_;
  u.previous_vp = u.vp;
  u.previous_in_w = u.in_w;
  u.previous_in_h = u.in_h;
}

// The collected scene, upscaled into the output image.
bool VulkanCommandProcessor::UpscalerUpscale() {
  Upscaler& u = *upscaler_;
  const ui::vulkan::VulkanDevice& vulkan_device = *GetVulkanDevice();
  const auto& dfn = vulkan_device.functions();
  // Waiting for the GPU ends the submission that is being recorded.
  auto idle = [this] {
    AwaitAllQueueOperationsCompletion();
    BeginSubmission(true);
  };
  bool& reset = u.reset;
  // The projection's planes and field of view: z = a * w + b along the view direction.
  const Matrix& m = u.vp;
  const double ww = m[3] * m[3] + m[7] * m[7] + m[11] * m[11];
  const double a = (m[2] * m[3] + m[6] * m[7] + m[10] * m[11]) / ww;
  const double b = m[14] - a * m[15];
  const double up = std::sqrt(m[1] * m[1] + m[5] * m[5] + m[9] * m[9]) / std::sqrt(ww);
  double near_z = a != 0.0 ? -b / a : 0.0, far_z = a != 1.0 ? b / (1.0 - a) : 0.0;
  if (!(near_z > 0.0) || !(far_z > near_z)) {
    near_z = 0.1;
    far_z = 10000.0;
  }

  sdk::Frame frame;
  auto image = [](const Upscaler::Image& i) {
    return sdk::Image{i.image, i.view, i.format, i.width, i.height};
  };
  frame.color = image(u.color);
  frame.depth = image(u.depth);
  frame.motion = image(u.motion);
  frame.output = image(u.output);
  frame.width = u.in_w;
  frame.height = u.in_h;
  frame.jitter[0] = u.jitter[0];
  frame.jitter[1] = u.jitter[1];
  frame.near_z = float(near_z);
  frame.far_z = float(far_z);
  frame.fov_y = float(2.0 * std::atan(1.0 / std::max(up, 1e-3)));
  const auto now = std::chrono::steady_clock::now();
  const float elapsed = std::chrono::duration<float, std::milli>(now - u.previous_time).count();
  u.previous_time = now;
  frame.frame_ms = elapsed > 1.0f && elapsed < 100.0f ? elapsed : 16.667f;

  const int32_t debug_view = REXCVAR_GET(upscaler_debug_view);
  const bool upscale = debug_view != 3 && sdk::Prepare(vulkan_device, u.kind, frame, [&] {
                         idle();
                         reset = true;
                         u.motion_draws.clear();  // (their index buffers may be gone)
                       });
  frame.reset = reset || !u.history;
  SubmitBarriers(true);

  const uint64_t evaluation = ++u.evaluations;
  if (evaluation == 1 || evaluation == 100 || (evaluation < 100000 && evaluation % 3600 == 0)) {
    REXGPU_INFO(
        "Upscaler: {} {}x{} -> {}x{}, {} draws ({} moving), near {:.2f} far {:.0f} fov {:.1f}, depth * {:.4f} + "
        "{:.4f}, reset {}, {} part(s)",
        sdk::KindTitle(u.kind), u.in_w, u.in_h, u.full_w, u.full_h, u.scene_draws, u.motion_draws.size(), near_z, far_z,
        frame.fov_y * 57.2958f, u.z_mul, u.z_add, frame.reset, u.parts.size());
  }

  // The moving objects, their matrices ready for the shader.
  struct MeshConstants {
    float to_clip[16];
    float to_clip_then[16];
    float size_depth[4];
    uint32_t index[4];
    uint32_t first[4];
  };
  struct Mesh {
    Upscaler::MotionDraw draw;
    MeshConstants constants;
    VkDescriptorBufferInfo buffers[2];
  };
  std::vector<Mesh> meshes;
  if (!reset && u.mesh_motion.pipeline && u.have_depth_mapping) {
    const VkDeviceSize alignment =
        std::max(vulkan_device.properties().minStorageBufferOffsetAlignment, VkDeviceSize(4));
    meshes.reserve(u.motion_draws.size());
    for (const Upscaler::MotionDraw& draw : u.motion_draws) {
      Mesh& mesh = meshes.emplace_back();
      mesh.draw = draw;
      const Matrix now = draw.has_world ? Multiply(draw.world, u.vp) : u.vp;
      const Matrix then = draw.has_world ? Multiply(draw.world_then, u.previous_vp) : u.previous_vp;
      for (int i = 0; i < 16; ++i) {
        mesh.constants.to_clip[i] = float(now[i]);
        mesh.constants.to_clip_then[i] = float(then[i]);
      }
      mesh.constants.size_depth[0] = float(u.in_w);
      mesh.constants.size_depth[1] = float(u.in_h);
      mesh.constants.size_depth[2] = u.z_mul;
      mesh.constants.size_depth[3] = u.z_add;
      mesh.constants.index[0] = draw.index_endian;
      mesh.constants.index[1] = draw.index_base;
      mesh.constants.index[2] = draw.stride;
      mesh.constants.index[3] = draw.vertex_endian;
      for (int i = 0; i < 2; ++i) {
        const VkDeviceSize at = VkDeviceSize(i ? draw.address_then : draw.address) * 4;
        const VkDeviceSize offset = at / alignment * alignment;
        mesh.constants.first[i] = uint32_t((at - offset) / 4);
        mesh.buffers[i] = {shared_memory_->buffer(), offset,
                           at - offset + VkDeviceSize(draw.vertex_dwords) * 4};
      }
      mesh.constants.first[2] = draw.vertex_dwords / draw.stride - 1;
      mesh.constants.first[3] = 0;
    }
  }

  const Upscaler::Pass mesh_motion = u.mesh_motion;
  const VkSampler nearest = u.nearest;
  const sdk::Kind kind = u.kind;
  deferred_command_buffer_.CmdCallback([=, &dfn, &vulkan_device](VkCommandBuffer cb) mutable {
    if (!meshes.empty()) {
      VkRenderingAttachmentInfo motion_attachment = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      motion_attachment.imageView = frame.motion.view;
      motion_attachment.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
      motion_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      motion_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      VkRenderingInfo rendering = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      rendering.renderArea.extent = {frame.width, frame.height};
      rendering.layerCount = 1;
      rendering.colorAttachmentCount = 1;
      rendering.pColorAttachments = &motion_attachment;
      dfn.vkCmdBeginRendering(cb, &rendering);
      const VkViewport viewport = {frame.jitter[0],     frame.jitter[1], float(frame.width),
                                   float(frame.height), 0.0f,            1.0f};
      dfn.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_motion.pipeline);
      dfn.vkCmdSetViewport(cb, 0, 1, &viewport);
      dfn.vkCmdSetScissor(cb, 0, 1, &rendering.renderArea);
      for (const Mesh& mesh : meshes) {
        const VkDescriptorImageInfo scene_depth = {nearest, frame.depth.view,
                                                   VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet writes[3] = {
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET},
            ImageWrite(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &scene_depth)};
        for (uint32_t i = 0; i < 2; ++i) {
          writes[i].dstBinding = i;
          writes[i].descriptorCount = 1;
          writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
          writes[i].pBufferInfo = &mesh.buffers[i];
        }
        dfn.vkCmdPushDescriptorSetKHR(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, mesh_motion.layout, 0, 3,
                                      writes);
        dfn.vkCmdPushConstants(cb, mesh_motion.layout,
                               VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(mesh.constants), &mesh.constants);
        dfn.vkCmdBindIndexBuffer(cb, mesh.draw.index_buffer, mesh.draw.index_offset,
                                 mesh.draw.index_type);
        dfn.vkCmdDrawIndexed(cb, mesh.draw.index_count, 1, 0, 0, 0);
      }
      dfn.vkCmdEndRendering(cb);
      FullBarrier(dfn, cb);
    }
    if (upscale) {
      sdk::Dispatch(vulkan_device, kind, cb, frame);
      FullBarrier(dfn, cb);
    }
  });
  UpscalerStateLost();
  return upscale;
}

void VulkanCommandProcessor::UpscalerShutdown() {
  if (GetVulkanDevice()) {
    sdk::ReleaseContexts();
  }
  if (!upscaler_) {
    return;
  }
  Upscaler& u = *upscaler_;
  const auto& dfn = GetVulkanDevice()->functions();
  const VkDevice device = GetVulkanDevice()->device();
  for (Upscaler::Image* image : {&u.color, &u.depth, &u.motion, &u.output}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImageView, device, image->view);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyImage, device, image->image);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkFreeMemory, device, image->memory);
  }
  for (Upscaler::Pass* pass : {&u.prepare, &u.compose, &u.mesh_motion}) {
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipeline, device, pass->pipeline);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyPipelineLayout, device, pass->layout);
    ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroyDescriptorSetLayout, device,
                                           pass->set_layout);
  }
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, u.nearest);
  ui::vulkan::util::DestroyAndNullHandle(dfn.vkDestroySampler, device, u.linear);
  upscaler_.reset();
}

}  // namespace rex::graphics::vulkan
