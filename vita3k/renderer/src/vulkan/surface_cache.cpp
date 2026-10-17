// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#include <renderer/vulkan/surface_cache.h>

#include <gxm/functions.h>
#include <renderer/functions.h>
#include <renderer/vulkan/gxm_to_vulkan.h>
#include <renderer/vulkan/state.h>
#include <renderer/vulkan/types.h>
#include <vkutil/vkutil.h>

#include <vulkan/vulkan_format_traits.hpp>

extern "C" {
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <mem/functions.h>
#include <stdexcept>
#include <util/align.h>
#include <util/log.h>

#include <algorithm>
#include <bit>
#include <cmath>

namespace renderer::vulkan {

static bool format_support_surface_sync(SceGxmColorBaseFormat format) {
    // U2F10F10F10 readback is repacked from the RGBA16F emulation below.
    return true;
}

static bool format_support_swizzle(SceGxmColorBaseFormat format) {
    // do we support something more than the identity swizzle
    // for now we do not support any texture whose component size
    // are all not the same or not a multiple of a byte
    return format != SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U2U10U10U10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4
        && format != SCE_GXM_COLOR_BASE_FORMAT_U1U5U5U5
        && format != SCE_GXM_COLOR_BASE_FORMAT_SE5M9M9M9
        && format != SCE_GXM_COLOR_BASE_FORMAT_F11F11F10
        && format != SCE_GXM_COLOR_BASE_FORMAT_U5U6U5;
}

static bool format_need_additional_memory(SceGxmColorBaseFormat format) {
    // we are using 4-component surfaces to emulate them
    // so we can't simply use the allocated memory for them
    return format == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8;
}
// What a copy of the image of a surface holds
static HostPixels get_host_pixels(const ColorSurfaceCacheInfo &surface) {
    const bool is_rgba8 = surface.texture.format == vk::Format::eR8G8B8A8Unorm || surface.texture.format == vk::Format::eR8G8B8A8Srgb;
    if (is_rgba8 && surface.format != SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8)
        return HostPixels::Rgba8;
    if (surface.texture.format == vk::Format::eR16G16B16A16Sfloat && surface.format != SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16)
        return HostPixels::Rgba16f;
    return HostPixels::Guest;
}

static bool has_guest_pixel_size(SceGxmColorBaseFormat format, vk::Format image_format) {
    return vk::blockSize(image_format) * 8 == gxm::bits_per_pixel(format);
}

static bool surface_sync_needs_f10_repack(const ColorSurfaceCacheInfo &surface) {
    return surface.format == SCE_GXM_COLOR_BASE_FORMAT_U2F10F10F10
        && surface.texture.format == vk::Format::eR16G16B16A16Sfloat;
}

static bool supports_tiled_surface_sync(const ColorSurfaceCacheInfo &surface) {
    const uint32_t bits_per_pixel = gxm::bits_per_pixel(surface.format);
    if (!bits_per_pixel || bits_per_pixel % 8)
        return false;

    const uint32_t bytes_per_pixel = bits_per_pixel / 8;
    return surface.original_width % 32 == 0 && surface.original_height % 32 == 0
        && surface.stride_bytes % bytes_per_pixel == 0
        && surface.stride_bytes / bytes_per_pixel == surface.original_width;
}

static uint8_t unorm8_to_unorm4(uint8_t value) {
    return static_cast<uint8_t>((static_cast<uint32_t>(value) * 15 + 127) / 255);
}

static void pack_rgba8_to_u4u4u4u4(uint8_t *dst, const uint8_t *src, uint32_t pixel_stride, const vk::Rect2D &region, const vk::ComponentMapping &swizzle) {
    const auto mapping = vkutil::color_to_texture_swizzle(swizzle, vkutil::rgba_mapping);
    const std::array components{ mapping.r, mapping.g, mapping.b, mapping.a };
    std::array<uint32_t, 4> channels;
    for (size_t i = 0; i < channels.size(); ++i) {
        if (components[i] < vk::ComponentSwizzle::eR || components[i] > vk::ComponentSwizzle::eA) {
            LOG_ERROR("Unsupported RGBA4444 surface swizzle: {}, {}, {}, {}",
                vk::to_string(swizzle.r), vk::to_string(swizzle.g), vk::to_string(swizzle.b), vk::to_string(swizzle.a));
            return;
        }
        channels[i] = static_cast<uint32_t>(components[i]) - static_cast<uint32_t>(vk::ComponentSwizzle::eR);
    }

    for (uint32_t y = region.offset.y; y < region.offset.y + region.extent.height; ++y) {
        uint8_t *dst_row = dst + static_cast<size_t>(y) * pixel_stride * sizeof(uint16_t);
        const uint8_t *src_row = src + static_cast<size_t>(y) * pixel_stride * 4;

        for (uint32_t x = region.offset.x; x < region.offset.x + region.extent.width; ++x) {
            const uint8_t r = unorm8_to_unorm4(src_row[x * 4 + channels[0]]);
            const uint8_t g = unorm8_to_unorm4(src_row[x * 4 + channels[1]]);
            const uint8_t b = unorm8_to_unorm4(src_row[x * 4 + channels[2]]);
            const uint8_t a = unorm8_to_unorm4(src_row[x * 4 + channels[3]]);
            const uint16_t packed = static_cast<uint16_t>((r << 12) | (g << 8) | (b << 4) | a);
            memcpy(dst_row + x * sizeof(packed), &packed, sizeof(packed));
        }
    }
}

static uint32_t half_to_f10(uint16_t half) {
    return (half & 0x8000) ? 0 : (half >> 5) & 0x3FF;
}

static uint32_t half_to_unorm2(uint16_t half) {
    if (half & 0x8000)
        return 0;
    // Round to the nearest of {0, 1/3, 2/3, 1}.
    return half >= 0x3AAB ? 3 : half >= 0x3800 ? 2
        : half >= 0x3155                       ? 1
                                               : 0;
}

static void pack_rgba16f_to_u2f10f10f10(uint8_t *dst, const uint8_t *src, uint32_t pixel_stride, uint32_t width, uint32_t height, uint32_t dst_stride_bytes) {
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *src_row = src + static_cast<size_t>(y) * pixel_stride * sizeof(uint64_t);
        uint8_t *dst_row = dst + static_cast<size_t>(y) * dst_stride_bytes;
        for (uint32_t x = 0; x < width; ++x) {
            std::array<uint16_t, 4> components{};
            std::memcpy(components.data(), src_row + static_cast<size_t>(x) * sizeof(uint64_t), sizeof(components));
            const uint32_t packed = half_to_f10(components[0])
                | (half_to_f10(components[1]) << 10)
                | (half_to_f10(components[2]) << 20)
                | (half_to_unorm2(components[3]) << 30);
            std::memcpy(dst_row + static_cast<size_t>(x) * sizeof(packed), &packed, sizeof(packed));
        }
    }
}

static void ensure_surface_sync_buffer(vkutil::Buffer &buffer, vkutil::DestroyQueue &destroy_queue, vk::DeviceSize required_size,
    const vma::AllocationCreateInfo &allocation_info = vkutil::vma_mapped_alloc) {
    if (!buffer.buffer || buffer.size < required_size) {
        destroy_queue.add_buffer(buffer);
        buffer = vkutil::Buffer(required_size);
        buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst, allocation_info);
    }
}

static void protect_surface(VKState &state, MemState &mem, ColorSurfaceCacheInfo &info) {
    const bool trap_reads = (info.tiling == SurfaceTiling::Linear
        && format_support_surface_sync(info.format));

    uint32_t addr_start = align(info.data.address(), KiB(4));
    uint32_t addr_end = align_down(info.data.address() + info.total_bytes, KiB(4));
    bool small_surface = addr_start >= addr_end;
    if (small_surface) {
        // we still need to protect something, even if it's not completely accurate
        addr_start = align_down(info.data.address(), KiB(4));
        addr_end = align(info.data.address() + info.total_bytes, KiB(4));
    }

    // Use MemPerm::None to trap both reads and writes for surfaces that support sync,
    // MemPerm::ReadOnly to trap only writes for other surfaces
    MemPerm perm = trap_reads ? MemPerm::None : MemPerm::ReadOnly;
    std::shared_ptr<bool> need_sync = trap_reads ? info.need_surface_sync : nullptr;
    // Don't track dirty for small surfaces to avoid false positives from unrelated writes
    std::shared_ptr<bool> dirty = small_surface ? nullptr : info.dirty;

    // A read of a surface that is synced gets what the GPU drew, instead of what was there at the last sync
    // (usually nothing). The first read starts the syncing, which keeps going after every scene on the
    // surface, so it is done before the read goes on, when nothing else holds up the threads it waits for.
    const Address surface_address = info.data.address();
    ProtectResolveCallback resolve;
    if (need_sync) {
        resolve = [&state, &mem, need_sync, surface_address](Address, bool write) {
            if (!write)
                renderer::sync_surface_for_cpu_read(state, mem, surface_address);
            *need_sync = true;
        };
    }

    add_protect(mem, addr_start, addr_end - addr_start, perm, [dirty, need_sync](Address, bool write) {
            if (write && dirty && !SurfaceSyncWriteScope::active())
                *dirty = true;
            // A read is left to the resolve callback, which starts the sync that sets this
            if (need_sync && write)
                *need_sync = true;
            return true; }, resolve);
}

ColorSurfaceCacheInfo::~ColorSurfaceCacheInfo() {
    sws_freeContext(sws_context);
}

void VKSurfaceCache::destroy_framebuffers(vk::ImageView view) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;
    for (auto it = framebuffer_array.begin(); it != framebuffer_array.end();) {
        // if the color of depth-stencil match the one of the render_target, this won't be used anymore
        if (it->first.first == view || it->first.second == view) {
            destroy_queue.add(it->second.standard);
            destroy_queue.add(it->second.shader_interlock);
            destroy_queue.add(it->second.storage_color_view);
            it = framebuffer_array.erase(it);
        } else {
            it = std::next(it);
        }
    }
}

void VKSurfaceCache::record_pending_cast(PendingCast &cast, VKContext &context) {
    // Without a macroblock flush, feedback samples the surface as it was before this recording.
    const bool pre_scene = cast.info->last_scene_rendered == context.scene_timestamp
        && context.scene_has_drawn && !context.scene_macroblock_flushed;
    if (!pre_scene && context.in_renderpass)
        context.stop_render_pass();
    cast.record(pre_scene ? context.prerender_cmd : context.render_cmd);
}

void VKSurfaceCache::perform_pending_casts(VKContext &context, uint16_t vert_texture_count, uint16_t frag_texture_count) {
    for (size_t i = 0; i < pending_casts.size();) {
        bool used = false;
        const auto matches = [&](vk::ImageView view) {
            return view && (pending_casts[i].view == view || pending_casts[i].mip_view == view);
        };
        for (uint16_t unit = 0; unit < frag_texture_count; ++unit) {
            if (matches(context.fragment_textures[unit].imageView)) {
                used = true;
                if (pending_casts[i].info->has_phase_view)
                    context.curr_frag_ublock.set_cast_sampler_bit(unit, false, false);
            }
        }
        for (uint16_t unit = 0; unit < vert_texture_count && !used; ++unit)
            used = matches(context.vertex_textures[unit].imageView);
        if (used) {
            PendingCast cast = std::move(pending_casts[i]);
            pending_casts.erase(pending_casts.begin() + i);
            record_pending_cast(cast, context);
            i = 0;
        } else {
            ++i;
        }
    }
}

void VKSurfaceCache::flush_all_pending_casts() {
    std::vector<PendingCast> casts;
    casts.swap(pending_casts);
    for (auto &cast : casts)
        record_pending_cast(cast, *static_cast<VKContext *>(state.context));
}

void VKSurfaceCache::destroy_casted_textures(ColorSurfaceCacheInfo &info) {
    flush_all_pending_casts();
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;
    for (auto &casted : info.casted_textures) {
        destroy_queue.add_buffer(casted.transition_buffer);
        destroy_queue.add(casted.mip_view);
        destroy_queue.add_image(casted.texture);
    }
    info.casted_textures.clear();
}

void VKSurfaceCache::destroy_surface(ColorSurfaceCacheInfo &info) {
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;
    for (auto it = last_written_surfaces.begin(); it != last_written_surfaces.end();) {
        if (it->second == &info)
            it = last_written_surfaces.erase(it);
        else
            ++it;
    }

    if (info.address_space)
        state.surface_state(*info.address_space)->surface_writes.remove_image(info.data.address());

    // don't forget to destroy in the right order
    destroy_casted_textures(info);

    destroy_framebuffers(info.texture.view);
    for (auto &alternate : info.alternate_views)
        destroy_framebuffers(alternate.view);
    if (info.gamma_view) {
        destroy_framebuffers(info.gamma_view);
        destroy_queue.add(info.gamma_view);
        info.gamma_view = nullptr;
    }
    for (auto &alternate : info.alternate_views)
        destroy_queue.add(alternate.view);
    info.alternate_views.clear();
    if (info.raw_image) {
        destroy_queue.add_image(*info.raw_image);
        info.raw_image.reset();
    }
    info.raw_image_valid = false;
    destroy_queue.add_image(info.texture);

    if (info.blit_image) {
        destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }
    destroy_queue.add(info.mip_view);
    info.mip_view = nullptr;
    if (info.copy_buffer) {
        destroy_queue.add_buffer(*info.copy_buffer);
        info.copy_buffer.reset();
    }
}

void VKSurfaceCache::destroy_surface(DepthStencilSurfaceCacheInfo &info) {
    for (auto &entry : pending_ds_scenes) {
        if (entry.second.surface == &info)
            entry.second.surface = nullptr;
    }
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    for (auto &read_only : info.read_surfaces) {
        destroy_queue.add_image(read_only.stencil_view);
        destroy_queue.add_image(read_only.depth_view);
    }
    info.read_surfaces.clear();

    if (info.blit_image) {
        destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }

    destroy_queue.add(info.depth_view);
    destroy_queue.add(info.stencil_view);

    destroy_framebuffers(info.texture.view);
    destroy_queue.add_image(info.texture);
}

VKSurfaceCache::VKSurfaceCache(VKState &state)
    : state(state) {
    color_surface_queue.init(max_surfaces_allowed);
    ds_surface_queue.init(max_surfaces_allowed);
}

void VKSurfaceCache::cleanup_process(MemState &mem) {
    for (auto &item : color_surface_queue.items) {
        auto &info = item.content;
        if (info.address_space != &mem)
            continue;
        color_address_lookup.erase({ &mem, info.data.address() });
        if (last_written_surface == &info)
            last_written_surface = nullptr;
        if (rendered_surface == &info)
            rendered_surface = nullptr;
        destroy_surface(info);
        info.address_space = nullptr;
        info.data = nullptr;
        color_surface_queue.set_as_lru(&info);
    }
    for (auto &item : ds_surface_queue.items) {
        auto &info = item.content;
        if (info.address_space != &mem)
            continue;
        depth_address_lookup.erase({ &mem, info.surface.depth_data.address() });
        stencil_address_lookup.erase({ &mem, info.surface.stencil_data.address() });
        destroy_surface(info);
        info.address_space = nullptr;
        info.surface = {};
        ds_surface_queue.set_as_lru(&info);
    }
    last_written_surfaces.erase(&mem);
    pending_ds_scenes.erase(&mem);
    cpu_surfaces_changed.erase(&mem);
}

void VKSurfaceCache::cleanup() {
    pending_casts.clear();
    pending_ds_scenes.clear();
    state.device.destroy(typeless_pipeline);
    state.device.destroy(typeless_pipeline_layout);
    state.device.destroy(typeless_descriptor_layout);
    state.device.destroy(typeless_shader);
    typeless_pipeline = nullptr;
    typeless_pipeline_layout = nullptr;
    typeless_descriptor_layout = nullptr;
    typeless_shader = nullptr;
    for (auto &frame : state.frames) {
        frame.typeless_descriptor.sets.clear();
        frame.typeless_descriptor.descriptors_idx = 0;
    }

    for (auto &[key, fb] : framebuffer_array) {
        state.device.destroy(fb.standard);
        state.device.destroy(fb.shader_interlock);
        state.device.destroy(fb.storage_color_view);
    }
    framebuffer_array.clear();

    for (auto &item : color_surface_queue.items) {
        auto &info = item.content;
        for (auto &casted : info.casted_textures) {
            casted.transition_buffer.destroy();
            if (casted.mip_view)
                state.device.destroy(casted.mip_view);
            casted.texture.destroy();
        }
        info.casted_textures.clear();

        for (const auto &alternate : info.alternate_views)
            state.device.destroy(alternate.view);
        info.alternate_views.clear();
        if (info.mip_view) {
            state.device.destroy(info.mip_view);
            info.mip_view = nullptr;
        }
        if (info.gamma_view) {
            state.device.destroy(info.gamma_view);
            info.gamma_view = nullptr;
        }

        if (info.blit_image)
            info.blit_image->destroy();
        if (info.copy_buffer)
            info.copy_buffer->destroy();
        info.copy_buffer.reset();

        if (info.raw_image)
            info.raw_image->destroy();
        info.raw_image.reset();
        info.raw_image_valid = false;

        info.texture.destroy();
    }

    for (auto &item : ds_surface_queue.items) {
        auto &info = item.content;
        for (auto &read_surface : info.read_surfaces) {
            read_surface.depth_view.destroy();
            read_surface.stencil_view.destroy();
        }
        info.read_surfaces.clear();

        if (info.depth_view) {
            state.device.destroy(info.depth_view);
            info.depth_view = nullptr;
        }
        if (info.stencil_view) {
            state.device.destroy(info.stencil_view);
            info.stencil_view = nullptr;
        }

        if (info.blit_image)
            info.blit_image->destroy();

        info.texture.destroy();
    }

    color_address_lookup.clear();
    depth_address_lookup.clear();
    stencil_address_lookup.clear();
    target = nullptr;
    last_written_surface = nullptr;
    rendered_surface = nullptr;
    cpu_surfaces_changed.clear();
    last_written_surfaces.clear();
}

void VKSurfaceCache::ensure_typeless_pipeline() {
    if (typeless_pipeline)
        return;

    const fs::path path = state.static_assets / "shaders-builtin" / "vulkan" / "surface_copy_typeless.comp.spv";
    typeless_shader = vkutil::load_shader(state.device, path);
    if (!typeless_shader) {
        LOG_ERROR("Cannot load typeless surface copy shader: {}", path.string());
        throw std::runtime_error("Cannot load typeless surface copy shader");
    }

    const std::array bindings{
        vk::DescriptorSetLayoutBinding{ 0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute },
        vk::DescriptorSetLayoutBinding{ 1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute }
    };
    vk::DescriptorSetLayoutCreateInfo descriptor_info{};
    descriptor_info.setBindings(bindings);
    typeless_descriptor_layout = state.device.createDescriptorSetLayout(descriptor_info);

    const vk::PushConstantRange constants{ vk::ShaderStageFlagBits::eCompute, 0, 10 * sizeof(uint32_t) };
    vk::PipelineLayoutCreateInfo layout_info{};
    layout_info.setSetLayouts(typeless_descriptor_layout);
    layout_info.setPushConstantRanges(constants);
    typeless_pipeline_layout = state.device.createPipelineLayout(layout_info);

    const vk::ComputePipelineCreateInfo pipeline_info{
        .stage = { .stage = vk::ShaderStageFlagBits::eCompute, .module = typeless_shader, .pName = "main" },
        .layout = typeless_pipeline_layout
    };
    const auto result = state.device.createComputePipeline(nullptr, pipeline_info);
    if (result.result != vk::Result::eSuccess) {
        LOG_ERROR("Cannot create typeless surface copy pipeline: {}", vk::to_string(result.result));
        throw std::runtime_error("Cannot create typeless surface copy pipeline");
    }
    typeless_pipeline = result.value;
}

vk::DescriptorSet VKSurfaceCache::retrieve_typeless_descriptor() {
    auto &descriptor = state.frame().typeless_descriptor;
    if (descriptor.descriptors_idx == descriptor.sets.size()) {
        constexpr uint32_t pack_size = 16;
        const vk::DescriptorPoolSize pool_size{ vk::DescriptorType::eStorageBuffer, 2 * pack_size * MAX_FRAMES_RENDERING };
        vk::DescriptorPoolCreateInfo pool_info{ .maxSets = pack_size * MAX_FRAMES_RENDERING };
        pool_info.setPoolSizes(pool_size);
        const auto pool = state.device.createDescriptorPool(pool_info);
        state.frame_descriptor_pools.push_back(pool);
        const std::vector<vk::DescriptorSetLayout> layouts(pack_size * MAX_FRAMES_RENDERING, typeless_descriptor_layout);
        vk::DescriptorSetAllocateInfo allocation{ .descriptorPool = pool };
        allocation.setSetLayouts(layouts);
        const auto sets = state.device.allocateDescriptorSets(allocation);
        for (uint32_t i = 0; i < MAX_FRAMES_RENDERING; ++i) {
            auto &frame_sets = state.frames[i].typeless_descriptor.sets;
            frame_sets.insert(frame_sets.end(), sets.begin() + i * pack_size, sets.begin() + (i + 1) * pack_size);
        }
    }
    return descriptor.sets[descriptor.descriptors_idx++];
}

void VKSurfaceCache::copy_typeless_scaled(vk::CommandBuffer cmd, const ColorSurfaceCacheInfo &source, const vkutil::Image &source_image, CastedTexture &dest,
    uint32_t width, uint32_t height, uint32_t data_delta, uint32_t source_bpp, uint32_t dest_bpp) {
    LOG_INFO_ONCE("Using resolution-aware typeless surface copies: {} {}x{} -> {} {}x{}, scale {}, guest byte offset {}, guest stride {}",
        vk::to_string(source_image.format), source.width, source.height, vk::to_string(dest.texture.format), width, height,
        state.res_multiplier, data_delta, source.stride_bytes);
    const auto &limits = state.physical_device_properties.limits;
    const vk::DeviceSize source_size = align(static_cast<vk::DeviceSize>(source.width) * source.height * source_bpp, vk::DeviceSize{ 4 });
    const vk::DeviceSize dest_size = align(static_cast<vk::DeviceSize>(width) * height * dest_bpp, vk::DeviceSize{ 4 });
    if (source_size > limits.maxStorageBufferRange || dest_size > limits.maxStorageBufferRange) {
        LOG_ERROR("Typeless copy requires buffers of {} and {} bytes, exceeding the GPU limit of {}", source_size, dest_size, limits.maxStorageBufferRange);
        throw std::runtime_error("Typeless surface copy exceeds GPU storage buffer range");
    }
    const vk::DeviceSize dest_offset = align(source_size, static_cast<vk::DeviceSize>(limits.minStorageBufferOffsetAlignment));
    const vk::DeviceSize buffer_size = dest_offset + dest_size;
    if (!dest.transition_buffer.buffer || dest.transition_buffer.size < buffer_size) {
        state.frame().destroy_queue.add_buffer(dest.transition_buffer);
        dest.transition_buffer = vkutil::Buffer(buffer_size);
        dest.transition_buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer);
    }
    ensure_typeless_pipeline();
    const auto buffer = dest.transition_buffer.buffer;
    vk::BufferMemoryBarrier barrier{
        .srcAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eTransferRead,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer,
        .size = VK_WHOLE_SIZE
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader | vk::PipelineStageFlagBits::eTransfer,
        vk::PipelineStageFlagBits::eTransfer, {}, {}, barrier, {});
    vk::BufferImageCopy copy{
        .imageSubresource = vkutil::color_subresource_layer,
        .imageExtent = { source.width, source.height, 1 }
    };
    cmd.copyImageToBuffer(source_image.image, vk::ImageLayout::eTransferSrcOptimal, buffer, copy);
    barrier.srcAccessMask = vk::AccessFlagBits::eTransferWrite | vk::AccessFlagBits::eTransferRead;
    barrier.dstAccessMask = vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eShaderWrite;
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eComputeShader, {}, {}, barrier, {});

    const auto descriptor = retrieve_typeless_descriptor();
    const std::array buffers{
        vk::DescriptorBufferInfo{ buffer, 0, source_size },
        vk::DescriptorBufferInfo{ buffer, dest_offset, dest_size }
    };
    std::array<vk::WriteDescriptorSet, 2> writes;
    for (uint32_t i = 0; i < writes.size(); ++i) {
        writes[i] = vk::WriteDescriptorSet{ .dstSet = descriptor, .dstBinding = i, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &buffers[i] };
    }
    state.device.updateDescriptorSets(writes, {});
    const struct {
        uint32_t source_width, source_height, dest_width, dest_height;
        uint32_t source_bpp, dest_bpp, byte_offset, row_offset;
        float scale;
        uint32_t interleave;
    } constants{
        source.width, source.height, width, height, source_bpp, dest_bpp,
        data_delta % source.stride_bytes, data_delta / source.stride_bytes, state.res_multiplier,
        !source.has_phase_view && source_bpp == 8 && dest_bpp == 4
                && width == 2 * source.width && data_delta % source.stride_bytes == 0
            ? 1U
            : 0U
    };
    static_assert(sizeof(constants) == 10 * sizeof(uint32_t));
    if (state.res_multiplier != 1.0f && source_bpp == 8 && dest_bpp == 4)
        LOG_INFO_ONCE("Packed 64-to-32-bit surface copy: interleave={}, explicit phase views={}, byte offset={}, widths={}->{}",
            constants.interleave, source.has_phase_view, constants.byte_offset, source.width, width);
    cmd.bindPipeline(vk::PipelineBindPoint::eCompute, typeless_pipeline);
    cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, typeless_pipeline_layout, 0, descriptor, {});
    cmd.pushConstants(typeless_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(constants), &constants);
    const uint32_t groups = static_cast<uint32_t>((dest_size / 4 + 63) / 64);
    const uint32_t groups_x = std::min(groups, limits.maxComputeWorkGroupCount[0]);
    cmd.dispatch(groups_x, (groups + groups_x - 1) / groups_x, 1);
    barrier.srcAccessMask = vk::AccessFlagBits::eShaderWrite;
    barrier.dstAccessMask = vk::AccessFlagBits::eTransferRead;
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eComputeShader, vk::PipelineStageFlagBits::eTransfer, {}, {}, barrier, {});
    copy.bufferOffset = dest_offset;
    copy.imageExtent = vk::Extent3D{ width, height, 1 };
    cmd.copyBufferToImage(buffer, dest.texture.image, vk::ImageLayout::eTransferDstOptimal, copy);
}

vk::ImageView VKSurfaceCache::create_surface_view(vk::Image image, vk::Format format, vk::ComponentMapping mapping) {
    const vk::ImageViewUsageCreateInfo usage{
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment
    };
    const vk::ImageViewCreateInfo info{
        .pNext = state.features.support_shader_interlock && format == vk::Format::eR8G8B8A8Srgb ? &usage : nullptr,
        .image = image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .components = mapping,
        .subresourceRange = vkutil::color_subresource_range
    };
    return state.device.createImageView(info);
}

vk::ImageView VKSurfaceCache::retrieve_color_surface_view(ColorSurfaceCacheInfo &info, vk::Format format) {
    if (format == info.texture.format)
        return info.texture.view;

    if (state.features.support_shader_interlock && format == vk::Format::eR8G8B8A8Srgb) {
        if (!info.gamma_view)
            info.gamma_view = create_surface_view(info.texture.image, format, vkutil::default_comp_mapping);
        return info.gamma_view;
    }
    return retrieve_alternate_view(info, format, vkutil::default_comp_mapping, 1, false);
}

bool VKSurfaceCache::try_upload_guest_content(ColorSurfaceCacheInfo &info, MemState &mem) {
    const uint32_t bytes_per_pixel = static_cast<uint32_t>(vk::blockSize(info.texture.format));
    const uint32_t pixel_stride = bytes_per_pixel ? info.stride_bytes / bytes_per_pixel : 0;
    const bool tiled_upload_supported = info.tiling == SurfaceTiling::Tiled && bytes_per_pixel
        && info.original_width % 32 == 0 && info.original_height % 32 == 0
        && pixel_stride == info.original_width;
    if (!state.features.enable_memory_mapping || (info.tiling != SurfaceTiling::Linear && !tiled_upload_supported)
        || !format_support_surface_sync(info.format) || info.swizzle.r != vk::ComponentSwizzle::eR
        || bytes_per_pixel != gxm::bits_per_pixel(info.format) / 8 || !bytes_per_pixel
        || info.stride_bytes % bytes_per_pixel || info.stride_bytes / bytes_per_pixel < info.original_width) {
        LOG_WARN_ONCE("Cannot upload CPU-written surface {:#x} ({}x{}, stride {} bytes) with format {} and tiling {}",
            info.data.address(), info.original_width, info.original_height, info.stride_bytes,
            vk::to_string(info.texture.format), static_cast<int>(info.tiling));
        return false;
    }

    const uint64_t upload_size = static_cast<uint64_t>(info.stride_bytes) * info.original_height;
    const uint64_t end_address = static_cast<uint64_t>(info.data.address()) + upload_size;
    if (!upload_size || end_address > std::numeric_limits<Address>::max()
        || !is_valid_addr_len(mem, info.data.address(), static_cast<uint32_t>(upload_size))) {
        LOG_WARN_ONCE("Cannot upload surface at {}: backing memory is not fully allocated", log_hex(info.data.address()));
        return false;
    }

    vkutil::Buffer upload(upload_size);
    upload.init_buffer(vk::BufferUsageFlagBits::eTransferSrc, vkutil::vma_mapped_alloc);
    const GuestMemoryRange range{ info.data.address(), static_cast<uint32_t>(upload_size) };
    const uint64_t pin = pin_guest_memory(mem, std::span(&range, 1));
    if (!upload.mapped_data || !pin) {
        if (pin)
            unpin_guest_memory(mem, pin);
        LOG_WARN("Cannot read surface contents at {}", log_hex(info.data.address()));
        return false;
    }
    auto *upload_data = static_cast<uint8_t *>(upload.mapped_data);
    bool copied = true;
    if (info.tiling == SurfaceTiling::Tiled) {
        const uint8_t *guest_data = Ptr<const uint8_t>(range.address).get(mem);
        copied = guest_data != nullptr;
        if (copied) {
            const uint32_t tile_count_x = info.original_width / 32;
            for (uint32_t y = 0; y < info.original_height; ++y) {
                for (uint32_t tile_x = 0; tile_x < tile_count_x; ++tile_x) {
                    const size_t tile_position = tile_x + static_cast<size_t>(y / 32) * tile_count_x;
                    const size_t tiled_offset = (tile_position * 1024 + (y % 32) * 32) * bytes_per_pixel;
                    const size_t linear_offset = (static_cast<size_t>(y) * pixel_stride + tile_x * 32) * bytes_per_pixel;
                    std::memcpy(upload_data + linear_offset, guest_data + tiled_offset, 32 * bytes_per_pixel);
                }
            }
        }
    } else {
        copied = copy_from_guest(mem, upload.mapped_data, range.address, range.size);
    }
    unpin_guest_memory(mem, pin);
    if (!copied) {
        LOG_WARN("Cannot read surface contents at {}", log_hex(info.data.address()));
        return false;
    }
    state.allocator.flushAllocation(upload.allocation, 0, VK_WHOLE_SIZE);

    const auto cmd = static_cast<VKContext *>(state.context)->prerender_cmd;
    const vk::BufferImageCopy copy{
        .bufferRowLength = info.stride_bytes / bytes_per_pixel,
        .bufferImageHeight = info.original_height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageExtent = { info.original_width, info.original_height, 1 }
    };
    if (state.res_multiplier == 1.0f) {
        info.texture.transition_to(cmd, vkutil::ImageLayout::TransferDst);
        cmd.copyBufferToImage(upload.buffer, info.texture.image, vk::ImageLayout::eTransferDstOptimal, copy);
    } else {
        if (!info.blit_image) {
            info.blit_image = std::make_unique<vkutil::Image>(info.original_width, info.original_height, info.texture.format);
            info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        }
        auto &native = *info.blit_image;
        native.transition_to_discard(cmd, vkutil::ImageLayout::TransferDst);
        cmd.copyBufferToImage(upload.buffer, native.image, vk::ImageLayout::eTransferDstOptimal, copy);
        native.transition_to(cmd, vkutil::ImageLayout::TransferSrc);
        info.texture.transition_to(cmd, vkutil::ImageLayout::TransferDst);
        const vk::ImageBlit blit{
            .srcSubresource = vkutil::color_subresource_layer,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{}, vk::Offset3D{ info.original_width, info.original_height, 1 } },
            .dstSubresource = vkutil::color_subresource_layer,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{}, vk::Offset3D{ info.width, info.height, 1 } }
        };
        cmd.blitImage(native.image, vk::ImageLayout::eTransferSrcOptimal, info.texture.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
    }
    info.texture.transition_to(cmd, vkutil::ImageLayout::ColorAttachmentReadWrite);
    // The upload only updates the float image, so its old raw companion is no longer usable.
    info.raw_image_valid = false;
    // Every upload keeps its own staging data until the submitting frame has completed.
    state.frame().destroy_queue.add_buffer(upload);
    return true;
}

uint32_t VKSurfaceCache::get_surface_mip_levels(vk::Format format, uint32_t width, uint32_t height) {
    if (state.res_multiplier <= 1.0f)
        return 1;

    auto it = mipmappable_formats.find(format);
    if (it == mipmappable_formats.end()) {
        constexpr vk::FormatFeatureFlags needed = vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eBlitDst | vk::FormatFeatureFlagBits::eSampledImageFilterLinear;
        const vk::FormatFeatureFlags features = state.physical_device.getFormatProperties(format).optimalTilingFeatures;
        it = mipmappable_formats.emplace(format, (features & needed) == needed).first;
    }

    if (!it->second)
        return 1;

    const uint32_t wanted = static_cast<uint32_t>(std::ceil(std::log2(state.res_multiplier))) + 1;
    return std::min<uint32_t>(wanted, std::bit_width(std::max(width, height)));
}

void VKSurfaceCache::generate_mipmaps(vk::CommandBuffer cmd_buffer, vkutil::Image &image, uint32_t mip_levels) {
    const auto level_barrier = [&](uint32_t level, uint32_t count, vk::AccessFlags src_access, vk::AccessFlags dst_access) {
        return vk::ImageMemoryBarrier{
            .srcAccessMask = src_access,
            .dstAccessMask = dst_access,
            .oldLayout = vk::ImageLayout::eGeneral,
            .newLayout = vk::ImageLayout::eGeneral,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image.image,
            .subresourceRange = { vk::ImageAspectFlagBits::eColor, level, count, 0, 1 }
        };
    };

    const vk::ImageMemoryBarrier start_barriers[] = {
        level_barrier(0, 1, vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite | vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferRead),
        level_barrier(1, mip_levels - 1, vk::AccessFlags(), vk::AccessFlagBits::eTransferWrite)
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer,
        vk::DependencyFlags(), {}, {}, start_barriers);

    int32_t width = static_cast<int32_t>(image.width);
    int32_t height = static_cast<int32_t>(image.height);
    for (uint32_t level = 1; level < mip_levels; level++) {
        const int32_t level_width = std::max(width / 2, 1);
        const int32_t level_height = std::max(height / 2, 1);
        const vk::ImageBlit blit{
            .srcSubresource = { vk::ImageAspectFlagBits::eColor, level - 1, 0, 1 },
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ width, height, 1 } },
            .dstSubresource = { vk::ImageAspectFlagBits::eColor, level, 0, 1 },
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ level_width, level_height, 1 } }
        };
        cmd_buffer.blitImage(image.image, vk::ImageLayout::eGeneral, image.image, vk::ImageLayout::eGeneral, blit, vk::Filter::eLinear);

        const vk::ImageMemoryBarrier barrier = level_barrier(level, 1, vk::AccessFlagBits::eTransferWrite, vk::AccessFlagBits::eTransferRead);
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), {}, {}, barrier);

        width = level_width;
        height = level_height;
    }

    const vk::ImageMemoryBarrier end_barrier = level_barrier(0, mip_levels, vk::AccessFlagBits::eTransferWrite,
        vk::AccessFlagBits::eShaderRead | vk::AccessFlagBits::eColorAttachmentRead | vk::AccessFlagBits::eColorAttachmentWrite);
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eVertexShader | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eColorAttachmentOutput,
        vk::DependencyFlags(), {}, {}, end_barrier);
}

vk::ImageView VKSurfaceCache::retrieve_alternate_view(ColorSurfaceCacheInfo &info, vk::Format format, vk::ComponentMapping mapping, uint32_t levels, bool sampled_only) {
    for (const auto &alternate : info.alternate_views) {
        if (alternate.format == format && alternate.mapping == mapping && alternate.levels == levels && alternate.sampled_only == sampled_only)
            return alternate.view;
    }

    const vk::ImageViewUsageCreateInfo sampled_usage{
        .usage = vk::ImageUsageFlagBits::eSampled
    };
    const vk::ImageViewCreateInfo view_info{
        .pNext = sampled_only ? &sampled_usage : nullptr,
        .image = info.texture.image,
        .viewType = vk::ImageViewType::e2D,
        .format = format,
        .components = mapping,
        .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, levels, 0, 1 }
    };
    const vk::ImageView view = state.device.createImageView(view_info);
    info.alternate_views.push_back({ view, format, mapping, levels, sampled_only });
    return view;
}

void VKSurfaceCache::init_color_surface_image(vkutil::Image &image, bool storage, uint32_t mip_levels) {
    // we might have to create a non-srgb/linear view later if this surface is used for presentation
    const bool need_mutable = (image.format == vk::Format::eR8G8B8A8Unorm || image.format == vk::Format::eR8G8B8A8Srgb);
    const vk::ImageCreateFlags image_create_flags = need_mutable ? vk::ImageCreateFlagBits::eMutableFormat : vk::ImageCreateFlags();
    const void *image_info_pNext = nullptr;
    if (support_image_format_specifier && need_mutable) {
        static const vk::Format view_formats[] = { vk::Format::eR8G8B8A8Unorm, vk::Format::eR8G8B8A8Srgb };
        static const vk::ImageFormatListCreateInfoKHR image_info_formats{
            .viewFormatCount = 2,
            .pViewFormats = view_formats
        };
        image_info_pNext = &image_info_formats;
    }

    vk::ImageUsageFlags surface_usages = vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eInputAttachment;
    if (storage)
        surface_usages |= vk::ImageUsageFlagBits::eStorage;
    image.init_image(surface_usages, vkutil::default_comp_mapping, image_create_flags, image_info_pNext, mip_levels);
}

void VKSurfaceCache::flush_scene_writes() {
    if (written_x1 > written_x0 && written_y1 > written_y0 && rendered_surface) {
        for (auto &casted : rendered_surface->casted_textures) {
            if (!casted.valid)
                continue;
            if (casted.dirty_x1 <= casted.dirty_x0 || casted.dirty_y1 <= casted.dirty_y0) {
                casted.dirty_x0 = written_x0;
                casted.dirty_y0 = written_y0;
                casted.dirty_x1 = written_x1;
                casted.dirty_y1 = written_y1;
            } else {
                casted.dirty_x0 = std::min(casted.dirty_x0, written_x0);
                casted.dirty_y0 = std::min(casted.dirty_y0, written_y0);
                casted.dirty_x1 = std::max(casted.dirty_x1, written_x1);
                casted.dirty_y1 = std::max(casted.dirty_y1, written_y1);
            }
        }
    }
    written_x0 = written_y0 = INT32_MAX;
    written_x1 = written_y1 = 0;
}

bool VKSurfaceCache::add_storage_to_rendered_surface() {
    if (!rendered_surface || rendered_surface->texture.has_storage)
        return false;

    ColorSurfaceCacheInfo &info = *rendered_surface;
    vkutil::Image &old_image = info.texture;
    VKContext &context = *static_cast<VKContext *>(state.context);
    vkutil::DestroyQueue &destroy_queue = state.frame().destroy_queue;

    // remember it for the next time this surface is created
    storage_surfaces.insert(info.data.address());

    vkutil::Image image(old_image.width, old_image.height, old_image.format);
    init_color_surface_image(image, true, info.mip_levels);

    const vk::ImageCopy image_copy{
        .srcSubresource = vkutil::color_subresource_layer,
        .dstSubresource = vkutil::color_subresource_layer,
        .extent = { old_image.width, old_image.height, 1 }
    };
    // the draws before the copy wrote the surface as a color attachment, which the render pass does not make visible
    const vk::MemoryBarrier source_barrier{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead
    };
    const auto copy_to_replacement = [&](vk::CommandBuffer cmd_buffer) {
        cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
            vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), source_barrier, {}, {});
        image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        cmd_buffer.copyImage(old_image.image, vkutil::get_underlying_layout(old_image.layout), image.image, vk::ImageLayout::eTransferDstOptimal, image_copy);
        image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    };

    // The prerender buffer is submitted before the render buffer, and the copies of this surface it holds (for
    // the textures cast from it) now read the replacement: fill it with the surface as the scene found it
    copy_to_replacement(context.prerender_cmd);
    if (info.mip_levels > 1) {
        vkutil::transition_image_layout_discard(context.prerender_cmd, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info.mip_levels - 1, 0, 1 });
        // the mip levels are made again from the next sample
        info.mipmap_scene = 0;
    }
    // then with what the draws of the scene so far made of it
    copy_to_replacement(context.render_cmd);

    // the views and framebuffers of the old image can still be used by the scenes in flight
    destroy_framebuffers(old_image.view);
    if (info.gamma_view) {
        destroy_framebuffers(info.gamma_view);
        destroy_queue.add(info.gamma_view);
        info.gamma_view = nullptr;
    }
    for (auto &alternate : info.alternate_views) {
        destroy_framebuffers(alternate.view);
        destroy_queue.add(alternate.view);
    }
    info.alternate_views.clear();
    destroy_queue.add(info.mip_view);
    info.mip_view = nullptr;
    destroy_queue.add_image(old_image);
    old_image = std::move(image);
    return true;
}

SurfaceRetrieveResult VKSurfaceCache::retrieve_color_surface_for_framebuffer(MemState &mem, SceGxmColorSurface *color) {
    // Create the key to access the cache struct
    const uint32_t address = color->data.address();

    const uint32_t original_width = color->width;
    const uint32_t original_height = color->height;

    uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    bool overlap = true;

    // Of course, this works under the assumption that range must be unique :D
    const SurfaceAddress cache_key{ &mem, address };
    auto ite = color_address_lookup.upper_bound(cache_key);
    if (ite == color_address_lookup.begin())
        // no match
        overlap = false;
    else {
        --ite;
        if (ite->first.address_space != &mem)
            overlap = false;
    }
    // ite is now the first item with an address lower or equal to key

    overlap = (overlap && (ite->first.address + ite->second->total_bytes) > address);

    while (!overlap && ite != color_address_lookup.begin() && std::prev(ite)->first.address_space == &mem) {
        --ite;
        overlap = static_cast<uint64_t>(ite->first.address) + ite->second->total_bytes > address;
    }

    const SceGxmColorBaseFormat base_format = gxm::get_base_format(color->colorFormat);
    vk::Format vk_format = color::translate_surface_format(base_format,
        state.support_native_rgba4_surface, state.features.support_shader_interlock);

    SurfaceTiling tiling;
    if (color->surfaceType == SCE_GXM_COLOR_SURFACE_LINEAR)
        tiling = SurfaceTiling::Linear;
    else if (color->surfaceType == SCE_GXM_COLOR_SURFACE_SWIZZLED)
        tiling = SurfaceTiling::Swizzled;
    else
        tiling = SurfaceTiling::Tiled;

    const bool is_srgb = color->gamma != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    uint32_t bytes_per_stride = color->strideInPixels * gxm::bits_per_pixel(base_format) / 8;
    // The tiles of the last row are whole in memory
    const SurfaceDesc surface = describe_color_surface(*color);
    uint32_t total_surface_size = surface.end() - address;

    VKContext *context = reinterpret_cast<VKContext *>(state.context);

    if (overlap) {
        ColorSurfaceCacheInfo &info = *ite->second;

        // There are four situations I think of:
        // 1. Different base address, lookup for write, in this case, if the cached surface range contains the given address, then
        // probably this cached surface has already been freed GPU-wise. So erase.
        // 2. Same base address, but width and height change to be larger, or format change if write. Remake a new one for both read and write situation.
        // 3. Out of cache range. In write case, create a new one, in read case, lul
        // 4. Read situation with smaller width and height, probably need to extract the needed region out.
        // 5. the surface is a gbuffer and we are currently trying to read the 2nd component, in this case key == ite->first + 4
        const bool addr_in_range_of_cache = uint64_t(address) + total_surface_size <= uint64_t(ite->first.address) + info.total_bytes + 4;
        const bool cache_probably_freed = (ite->first.address != address) && addr_in_range_of_cache;
        // below 1x two guest sizes can have the same host size
        const bool surface_extent_changed = info.original_height < original_height || bytes_per_stride != info.stride_bytes || tiling != info.tiling;
        bool surface_stat_changed = false;

        if (ite->first.address == address)
            surface_stat_changed = surface_extent_changed || info.original_width < original_width || base_format != info.format;

        const bool invalidated = cache_probably_freed || surface_stat_changed || !addr_in_range_of_cache;
        if (invalidated) {
            destroy_surface(info);
            color_address_lookup.erase(ite);
            color_surface_queue.set_as_lru(&info);
        } else {
            color_surface_queue.set_as_mru(&info);

            info.guest_format = color->colorFormat;
            // A smaller scene leaves the rest of the image as it is
            const SurfaceDesc whole = surface.widened(mem, info.original_width, info.original_height);
            if (state.surface_state(mem)->surface_writes.begin_scene(state, mem, whole, false) && load_color_surface(mem, info, whole))
                state.surface_state(mem)->surface_writes.mark_loaded(whole.address);

            last_written_surface = &info;
            rendered_surface = &info;
            last_written_surfaces[&mem] = &info;
            info.written_scene = context->scene_timestamp;

            // if this surface has not been rendered to for the last 60 frames, consider it is not safe not to render all shaders to it
            constexpr uint64_t big_delay_between_frames = 60;
            state.pipeline_cache.can_use_deferred_compilation = state.frame_timestamp - info.last_frame_rendered < big_delay_between_frames;
            info.last_frame_rendered = state.frame_timestamp;
            info.last_scene_rendered = context->scene_timestamp;

            return { retrieve_color_surface_view(info, vk_format), &info.texture, &info };
        }
    }

    // get the least recently used (probably unused) color surface
    ColorSurfaceCacheInfo &info_added = *color_surface_queue.get_lru();
    if (info_added.texture.image) {
        // the image may be the only copy of its last scene
        const Address evicted = info_added.data.address();
        store_skipped_surfaces(state, *info_added.address_space, evicted, evicted + 1);
        // deferred destruction of the existing surface
        destroy_surface(info_added);
    }
    if (info_added.data && (info_added.address_space != &mem || info_added.data.address() != address))
        info_added.has_phase_view = false;
    if (info_added.data)
        color_address_lookup.erase({ info_added.address_space, info_added.data.address() });

    color_surface_queue.set_as_mru(&info_added);
    info_added.last_frame_rendered = state.frame_timestamp;
    info_added.last_scene_rendered = context->scene_timestamp;
    info_added.written_back_scene = 0;

    color_address_lookup[cache_key] = &info_added;

    info_added.width = width;
    info_added.height = height;
    info_added.original_width = original_width;
    info_added.original_height = original_height;
    info_added.stride_bytes = bytes_per_stride;
    info_added.data = color->data;
    info_added.address_space = &mem;
    info_added.total_bytes = total_surface_size;
    info_added.format = base_format;
    info_added.guest_format = color->colorFormat;
    info_added.tiling = tiling;
    // only remember the swizzle here, it will be useful if we get to present or sample from this image with a different swizzle
    info_added.swizzle = color::translate_swizzle(color->colorFormat);

    vkutil::Image &image = info_added.texture;
    image.width = width;
    image.height = height;
    image.format = state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb
        ? vk::Format::eR8G8B8A8Unorm
        : vk_format;
    image.layout = vkutil::ImageLayout::Undefined;

    info_added.mip_levels = get_surface_mip_levels(vk_format, image.width, image.height);
    info_added.written_scene = context->scene_timestamp;
    info_added.mipmap_scene = 0;
    init_color_surface_image(image, state.features.support_shader_interlock && storage_surfaces.contains(address), info_added.mip_levels);

    // do it in the prerender if we read from this texture in the same scene (although this would be useless)
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;
    // must do a first transition to draw the placeholder color
    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);

    vk::ClearColorValue clear_color{ std::array<float, 4>({ 0.0f, 0.0f, 0.0f, 0.0f }) };
    cmd_buffer.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_color, vkutil::color_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    if (info_added.mip_levels > 1)
        vkutil::transition_image_layout_discard(cmd_buffer, image.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite,
            { vk::ImageAspectFlagBits::eColor, 1, info_added.mip_levels - 1, 0, 1 });

    last_written_surface = &info_added;
    rendered_surface = &info_added;
    info_added.raw_image_valid = false;
    if (state.features.preserve_f16_nan_as_u16 && base_format == SCE_GXM_COLOR_BASE_FORMAT_F16F16F16F16) {
        info_added.raw_image = std::make_unique<vkutil::Image>(width, height, vk::Format::eR16G16B16A16Uint);
        auto &raw = *info_added.raw_image;
        raw.init_image(vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eInputAttachment
            | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        raw.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
        const vk::ClearColorValue raw_zero{ .uint32 = std::array<uint32_t, 4>{} };
        cmd_buffer.clearColorImage(raw.image, vk::ImageLayout::eTransferDstOptimal, raw_zero, vkutil::color_subresource_range);
        raw.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
        info_added.raw_image_valid = true;
    }

    last_written_surfaces[&mem] = &info_added;
    info_added.need_surface_sync = std::make_shared<bool>(false);
    info_added.dirty = std::make_shared<bool>(false);
    if (state.surface_state(mem)->surface_writes.begin_scene(state, mem, surface, true) && load_color_surface(mem, info_added, surface))
        state.surface_state(mem)->surface_writes.mark_loaded(surface.address);

    // it's not impossible that this surface will be rendered once and only used after, so do not skip any shader on it
    state.pipeline_cache.can_use_deferred_compilation = false;

    return { retrieve_color_surface_view(info_added, vk_format), &info_added.texture, &info_added };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_color_surface_as_texture(MemState &mem, Address surface, const SceGxmTexture &texture, const SceGxmColorBaseFormat base_format, TextureViewport *texture_viewport, bool base_level_only) {
    if (texture.texture_type() == SCE_GXM_TEXTURE_CUBE || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY)
        return std::nullopt;
    // Create the key to access the cache struct
    const uint32_t address = (texture.data_addr << 2);

    const uint32_t original_width = gxm::get_width(texture);
    const uint32_t original_height = gxm::get_height(texture);

    const uint32_t width = static_cast<uint32_t>(original_width * state.res_multiplier);
    const uint32_t height = static_cast<uint32_t>(original_height * state.res_multiplier);

    const auto ite = color_address_lookup.find({ &mem, surface });
    if (ite == color_address_lookup.end() || address < surface)
        return std::nullopt;

    const vk::ComponentMapping swizzle = texture::translate_swizzle(gxm::get_format(texture));
    vk::Format vk_format = color::translate_surface_format(base_format,
        state.support_native_rgba4_surface, state.features.support_shader_interlock);

    const bool is_srgb = texture.gamma_mode != 0;
    if (is_srgb) {
        if (vk_format == vk::Format::eR8G8B8A8Unorm) {
            vk_format = vk::Format::eR8G8B8A8Srgb;
        } else {
            LOG_WARN_ONCE("Trying to use gamma correction with non-compatible format {}", vk::to_string(vk_format));
        }
    }

    uint32_t stride_bytes = 0;
    SurfaceTiling tiling = SurfaceTiling::Swizzled;
    if (texture.texture_type() == SCE_GXM_TEXTURE_LINEAR_STRIDED) {
        stride_bytes = gxm::get_stride_in_bytes(texture);
        tiling = SurfaceTiling::Linear;
    } else {
        uint32_t pixel_stride = original_width;
        switch (texture.texture_type()) {
        case SCE_GXM_TEXTURE_LINEAR:
            // when the texture is linear, the stride should be aligned to 8 pixels
            tiling = SurfaceTiling::Linear;
            pixel_stride = align(pixel_stride, 8);
            break;
        case SCE_GXM_TEXTURE_TILED:
            // tiles are 32x32
            tiling = SurfaceTiling::Tiled;
            pixel_stride = align(pixel_stride, 32);
            break;
        case SCE_GXM_TEXTURE_SWIZZLED_ARBITRARY:
            pixel_stride = next_power_of_two(pixel_stride);
            break;
        default:
            break;
        }
        stride_bytes = pixel_stride * gxm::bits_per_pixel(base_format) / 8;
    }
    uint32_t total_surface_size = stride_bytes * original_height;
    // A part of a surface ends before the end of its last row
    if (tiling == SurfaceTiling::Linear)
        total_surface_size -= stride_bytes - std::min<uint32_t>(stride_bytes, original_width * gxm::bits_per_pixel(base_format) / 8);

    ColorSurfaceCacheInfo &info = *ite->second;

    if (base_format != info.format) {
        // the pixels of the images can't be copied to each other
        if (!has_guest_pixel_size(base_format, vk_format) || !has_guest_pixel_size(info.format, info.texture.format))
            return std::nullopt;
        // A copy would keep the component order of the image. With surface sync guest memory has the right one.
        if (!state.disable_surface_sync
            && (base_format == SCE_GXM_COLOR_BASE_FORMAT_U4U4U4U4 || !holds_guest_bits(info.guest_format, get_host_pixels(info))))
            return std::nullopt;
    }

    if (tiling != info.tiling || info.stride_bytes != stride_bytes)
        // if the tiling is different, also don't try to match them
        // about the strides, I've yet to see a case where the byte stride is different
        return std::nullopt;

    // Check if we can use this surface
    bool addr_in_range_of_cache = ((address + total_surface_size) <= (ite->first.address + info.total_bytes + 4));

    if (ite->first.address != address && !addr_in_range_of_cache)
        // persona 4 sample from the top of a texture while the bottom wasn't rendered to, the fact that both the surface and
        // the texture start at the same location should be enough
        return std::nullopt;

    uint32_t bytes_per_pixel_requested = gxm::bits_per_pixel(base_format) / 8;
    uint32_t bytes_per_pixel_in_store = gxm::bits_per_pixel(info.format) / 8;

    if (std::max(bytes_per_pixel_requested, bytes_per_pixel_in_store) % std::min(bytes_per_pixel_requested, bytes_per_pixel_in_store) != 0)
        return std::nullopt;

    // TODO: this is true only for linear textures (and also kind of for tiled textures) (and in this case start_x = 0),
    // for swizzled textures this is different
    const uint32_t data_delta = address - ite->first.address;
    uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / stride_bytes) * state.res_multiplier);
    uint32_t start_x = static_cast<uint32_t>((data_delta % stride_bytes) / bytes_per_pixel_requested * state.res_multiplier);

    const bool is_typeless_cast = bytes_per_pixel_requested != bytes_per_pixel_in_store;
    const bool cast_phase_hi = is_typeless_cast
        && ((data_delta % stride_bytes) % bytes_per_pixel_in_store) / bytes_per_pixel_requested != 0;
    if (cast_phase_hi && !info.has_phase_view) {
        info.has_phase_view = true;
        for (auto &casted : info.casted_textures)
            casted.scene_timestamp = 0;
    }

    // In pixels of the texture
    const uint32_t image_width = info.width * bytes_per_pixel_in_store / bytes_per_pixel_requested;
    if (start_x >= image_width || start_sourced_line >= info.height)
        return std::nullopt;

    if (static_cast<uint16_t>(start_sourced_line + height) > info.height)
        LOG_WARN_ONCE("Trying to use texture partially in the surface cache");

    // We should be able to use this texture, so set it as mru
    color_surface_queue.set_as_mru(&info);

    const vk::ImageView color_handle_view = reinterpret_cast<VKContext *>(state.context)->current_color_view;
    const bool is_same_image = (color_handle_view == info.texture.view)
        || std::ranges::any_of(info.alternate_views, [&](const auto &alternate) { return alternate.view == color_handle_view; })
        || (info.gamma_view && color_handle_view == info.gamma_view);
    // the interlock storage image is UNORM, its sRGB views can only be sampled
    const bool sampled_only = state.features.support_shader_interlock && vk_format == vk::Format::eR8G8B8A8Srgb;

    const auto sample_whole_surface = [&](bool use_alternate, vk::ComponentMapping mapping) -> TextureLookupResult {
        // blits average in the storage format, which only matches the read when it uses the same format
        if ((info.mip_levels == 1) || base_level_only || (use_alternate && (vk_format != info.texture.format))) {
            if (!use_alternate)
                return { info.texture.view, info.texture.layout, info.texture.format };

            return { retrieve_alternate_view(info, vk_format, mapping, 1, sampled_only), info.texture.layout, vk_format };
        }

        const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;
        if ((info.mipmap_scene <= info.written_scene || last_written_surfaces[&mem] == &info) && info.mipmap_scene != scene_timestamp) {
            generate_mipmaps(reinterpret_cast<VKContext *>(state.context)->prerender_cmd, info.texture, info.mip_levels);
            info.mipmap_scene = scene_timestamp;
        }

        if (use_alternate)
            return { retrieve_alternate_view(info, vk_format, mapping, info.mip_levels, sampled_only), info.texture.layout, vk_format, true };

        if (!info.mip_view) {
            vk::ImageViewCreateInfo view_info{
                .image = info.texture.image,
                .viewType = vk::ImageViewType::e2D,
                .format = info.texture.format,
                .components = vkutil::default_comp_mapping,
                .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, info.mip_levels, 0, 1 }
            };
            info.mip_view = state.device.createImageView(view_info);
        }
        return { info.mip_view, info.texture.layout, info.texture.format, true };
    };
    const bool native_point_texture = state.res_multiplier != std::floor(state.res_multiplier)
        && original_width <= 256 && original_height <= 256
        && base_format == info.format && vk_format == info.texture.format
        && start_x + width <= info.width && start_sourced_line + height <= info.height
        && texture.min_filter == SCE_GXM_TEXTURE_FILTER_POINT && texture.mag_filter == SCE_GXM_TEXTURE_FILTER_POINT;

    // Resample partial-width reads, but never numerically convert a raw format reinterpretation.
    const bool native_size_cast = native_point_texture
        || (bytes_per_pixel_requested == bytes_per_pixel_in_store && vk_format == info.texture.format
            && (start_x != 0 || width != info.width));

    if (state.features.use_texture_viewport && base_format == info.format && !native_point_texture) {
        // use a texture viewport
        *texture_viewport = {
            .ratio = {
                original_width / static_cast<float>(info.original_width),
                original_height / static_cast<float>(info.original_height) },
            .offset = { start_x / static_cast<float>(info.width), start_sourced_line / static_cast<float>(info.height) }
        };

        // use the other view with the correct swizzle / gamma correction if anything differs
        const bool use_alternate = vk_format != info.texture.format || swizzle != info.swizzle;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(info.swizzle, swizzle));
        result.format = info.texture.format;
        return result;
    }

    if (is_same_image || (start_sourced_line != 0) || (start_x != 0) || (info.width != width) || (info.height != height) || (info.format != base_format) || native_point_texture) {
        const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

        std::vector<CastedTexture> &casted_vec = info.casted_textures;

        CastedTexture *casted = nullptr;

        // Look in cast cache and grab one. The cache really does not store immediate grab on now, but rather to reduce the synchronization in the pipeline (use different texture)
        for (size_t i = 0; i < casted_vec.size();) {
            if ((casted_vec[i].cropped_height == height) && (casted_vec[i].cropped_width == width) && (casted_vec[i].cropped_y == start_sourced_line) && (casted_vec[i].cropped_x == start_x) && (casted_vec[i].format == base_format) && casted_vec[i].texture.format == vk_format) {
                casted = &casted_vec[i];

                const bool copy_pending = std::any_of(pending_casts.begin(), pending_casts.end(),
                    [casted](const PendingCast &pending) { return pending.view == casted->texture.view; });
                if (casted->scene_timestamp == scene_timestamp && (!is_same_image || copy_pending)) {
                    // Already copied or queued for this scene.
                    return TextureLookupResult{
                        (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
                        copy_pending ? (casted->mip_view ? vkutil::ImageLayout::ColorAttachmentReadWrite : vkutil::ImageLayout::SampledImage) : casted->texture.layout,
                        casted->texture.format,
                        (casted->mip_view != nullptr) && !base_level_only,
                        is_typeless_cast && !info.has_phase_view,
                        cast_phase_hi
                    };
                }

                break;
            } else {
                i++;
            }
        }

        const bool casted_is_new = casted == nullptr;
        const bool image_to_image = bytes_per_pixel_requested == bytes_per_pixel_in_store;
        const int32_t copy_width = static_cast<int32_t>(std::min<uint32_t>(width, image_width - start_x));
        const int32_t copy_height = static_cast<int32_t>(std::min<uint32_t>(height, info.height - start_sourced_line));
        int32_t part_x0 = 0, part_y0 = 0, part_x1 = copy_width, part_y1 = copy_height;
        bool partial_copy = false;
        if (casted && casted->valid && image_to_image && !native_size_cast && !is_same_image) {
            part_x0 = std::max<int32_t>(casted->dirty_x0 - static_cast<int32_t>(start_x), 0);
            part_y0 = std::max<int32_t>(casted->dirty_y0 - static_cast<int32_t>(start_sourced_line), 0);
            part_x1 = std::min<int32_t>(casted->dirty_x1 - static_cast<int32_t>(start_x), copy_width);
            part_y1 = std::min<int32_t>(casted->dirty_y1 - static_cast<int32_t>(start_sourced_line), copy_height);
            casted->dirty_x0 = casted->dirty_y0 = casted->dirty_x1 = casted->dirty_y1 = 0;
            casted->scene_timestamp = scene_timestamp;
            if (part_x1 <= part_x0 || part_y1 <= part_y0)
                return TextureLookupResult{
                    (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
                    casted->texture.layout,
                    casted->texture.format,
                    (casted->mip_view != nullptr) && !base_level_only,
                    is_typeless_cast && !info.has_phase_view,
                    cast_phase_hi
                };
            partial_copy = true;
        }
        if (casted == nullptr) {
            // Try to crop + cast
            casted_vec.resize(casted_vec.size() + 1);
            casted = &casted_vec[casted_vec.size() - 1];
            *casted = CastedTexture{
                .cropped_x = start_x,
                .cropped_y = start_sourced_line,
                .cropped_width = width,
                .cropped_height = height,
                .format = base_format
            };
            casted->texture.width = native_size_cast ? original_width : width;
            casted->texture.height = native_size_cast ? original_height : height;
            casted->texture.format = vk_format;

            // find the swizzle we need to apply
            const std::uint8_t components_in_store = vk::componentCount(info.texture.format);
            const std::uint8_t components_requested = vk::componentCount(vk_format);
            vk::ComponentMapping resulting_swizzle;
            // Only take into consideration the current swizzle when it makes sense
            // (Not perfect but better than doing this all the time)
            if (bytes_per_pixel_requested == bytes_per_pixel_in_store && components_in_store == components_requested)
                resulting_swizzle = vkutil::color_to_texture_swizzle(info.swizzle, swizzle);
            else
                resulting_swizzle = swizzle;

            casted->mip_levels = get_surface_mip_levels(vk_format, casted->texture.width, casted->texture.height);
            casted->texture.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc, resulting_swizzle, vk::ImageCreateFlags(), nullptr, casted->mip_levels);
            if (casted->mip_levels > 1) {
                vk::ImageViewCreateInfo view_info{
                    .image = casted->texture.image,
                    .viewType = vk::ImageViewType::e2D,
                    .format = vk_format,
                    .components = resulting_swizzle,
                    .subresourceRange = { vk::ImageAspectFlagBits::eColor, 0, casted->mip_levels, 0, 1 }
                };
                casted->mip_view = state.device.createImageView(view_info);
            }
        }

        casted->scene_timestamp = scene_timestamp;
        const size_t casted_index = static_cast<size_t>(casted - casted_vec.data());
        vk::Filter cast_filter = vk::Filter::eNearest;
        if (native_size_cast && !native_point_texture
            && (state.physical_device.getFormatProperties(info.texture.format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear))
            cast_filter = vk::Filter::eLinear;
        auto record_cast = [this, info_ptr = &info, casted_index, casted_is_new, native_size_cast, cast_filter,
                               bytes_per_pixel_requested, bytes_per_pixel_in_store, width, height,
                               start_x, start_sourced_line, data_delta, stride_bytes, copy_width, copy_height,
                               partial_copy, part_x0, part_y0, part_x1, part_y1](vk::CommandBuffer cmd_buffer) {
            auto &info = *info_ptr;
            auto *casted = &info.casted_textures[casted_index];
            if (casted_is_new) {
                const vk::ImageSubresourceRange base_level{ vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1 };
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, base_level);
                if (casted->mip_levels > 1) {
                    const vk::ImageSubresourceRange mip_range{ vk::ImageAspectFlagBits::eColor, 1, casted->mip_levels - 1, 0, 1 };
                    vkutil::transition_image_layout_discard(cmd_buffer, casted->texture.image, vkutil::ImageLayout::Undefined, vkutil::ImageLayout::ColorAttachmentReadWrite, mip_range);
                }
            } else if (partial_copy) {
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
            } else {
                casted->texture.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
            }
            auto &source_image = info.raw_image_valid && info.raw_image && info.format != casted->format ? *info.raw_image : info.texture;
            source_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);

            const vk::MemoryBarrier source_barrier{
                .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
                .dstAccessMask = vk::AccessFlagBits::eTransferRead
            };
            cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader | vk::PipelineStageFlagBits::eTransfer,
                vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags(), source_barrier, {}, {});

            if (bytes_per_pixel_requested == bytes_per_pixel_in_store && native_size_cast) {
                const vk::Offset3D src_begin{ static_cast<int32_t>(start_x), static_cast<int32_t>(start_sourced_line), 0 };
                const vk::Offset3D src_end{ static_cast<int32_t>(std::min(start_x + width, static_cast<uint32_t>(info.width))),
                    static_cast<int32_t>(std::min(start_sourced_line + height, static_cast<uint32_t>(info.height))), 1 };
                const vk::Rect2D region{ vk::Offset2D{}, { casted->texture.width, casted->texture.height } };
                const vk::ImageBlit blit{
                    .srcSubresource = vkutil::color_subresource_layer,
                    .srcOffsets = std::array<vk::Offset3D, 2>{ src_begin, src_end },
                    .dstSubresource = vkutil::color_subresource_layer,
                    .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ region.offset.x, region.offset.y, 0 }, vk::Offset3D{ region.offset.x + static_cast<int32_t>(region.extent.width), region.offset.y + static_cast<int32_t>(region.extent.height), 1 } },
                };
                cmd_buffer.blitImage(source_image.image, vk::ImageLayout::eTransferSrcOptimal, casted->texture.image, vk::ImageLayout::eTransferDstOptimal, blit, cast_filter);
            } else if (bytes_per_pixel_requested == bytes_per_pixel_in_store) {
                vk::ImageCopy image_copy{
                    .srcSubresource = vkutil::color_subresource_layer,
                    .srcOffset = { static_cast<int32_t>(start_x) + part_x0, static_cast<int32_t>(start_sourced_line) + part_y0, 0 },
                    .dstSubresource = vkutil::color_subresource_layer,
                    .dstOffset = { part_x0,
                        part_y0,
                        0 },
                    .extent = {
                        // Don't try to copy what is in the stride
                        static_cast<uint32_t>(part_x1 - part_x0),
                        static_cast<uint32_t>(part_y1 - part_y0),
                        1 }
                };
                cmd_buffer.copyImage(source_image.image, vk::ImageLayout::eTransferSrcOptimal, casted->texture.image, vk::ImageLayout::eTransferDstOptimal, image_copy);
            } else if (state.res_multiplier != 1.0f
                && vk::blockSize(info.texture.format) == bytes_per_pixel_in_store
                && vk::blockSize(casted->texture.format) == bytes_per_pixel_requested) {
                copy_typeless_scaled(cmd_buffer, info, source_image, *casted, width, height, data_delta, bytes_per_pixel_in_store, bytes_per_pixel_requested);
            } else {
                LOG_INFO_ONCE("Game is doing typeless copies");
                // We must use a transition buffer
                vk::DeviceSize buffer_size = stride_bytes * static_cast<size_t>(state.res_multiplier * align(height, 4)) + start_x * bytes_per_pixel_requested;
                if (!casted->transition_buffer.buffer || casted->transition_buffer.size < buffer_size) {
                    // create or re-create the buffer
                    state.frame().destroy_queue.add_buffer(casted->transition_buffer);
                    casted->transition_buffer = vkutil::Buffer(buffer_size);
                    casted->transition_buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eTransferSrc);
                }

                // copy the image to the buffer
                const uint32_t src_pixel_stride = static_cast<uint32_t>((info.stride_bytes / bytes_per_pixel_in_store) * state.res_multiplier);
                vk::BufferImageCopy copy_image_buffer{
                    .bufferOffset = 0,
                    .bufferRowLength = src_pixel_stride,
                    .bufferImageHeight = height,
                    .imageSubresource = vkutil::color_subresource_layer,
                    .imageOffset = { 0, static_cast<int>(start_sourced_line), 0 },
                    .imageExtent = { info.width, static_cast<uint32_t>(copy_height), 1 }
                };
                cmd_buffer.copyImageToBuffer(source_image.image, vk::ImageLayout::eTransferSrcOptimal, casted->transition_buffer.buffer, copy_image_buffer);

                const vk::BufferMemoryBarrier barrier{
                    .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
                    .dstAccessMask = vk::AccessFlagBits::eTransferRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = casted->transition_buffer.buffer,
                    .size = VK_WHOLE_SIZE
                };
                cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eTransfer, {}, {}, barrier, {});

                // then the buffer to the image
                const uint32_t dst_pixel_stride = (stride_bytes / bytes_per_pixel_requested) * state.res_multiplier;
                copy_image_buffer
                    .setBufferOffset(start_x * bytes_per_pixel_requested)
                    .setBufferRowLength(dst_pixel_stride)
                    .setImageOffset({ 0, 0, 0 })
                    .setImageExtent({ static_cast<uint32_t>(copy_width), static_cast<uint32_t>(copy_height), 1 });
                cmd_buffer.copyBufferToImage(casted->transition_buffer.buffer, casted->texture.image, vk::ImageLayout::eTransferDstOptimal, copy_image_buffer);
            }
            source_image.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
            if (casted->mip_view) {
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
                generate_mipmaps(cmd_buffer, casted->texture, casted->mip_levels);
            } else {
                casted->texture.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage);
            }
            casted->valid = true;
        };
        pending_casts.push_back({ casted->texture.view, casted->mip_view, &info, std::move(record_cast) });

        return TextureLookupResult{
            (casted->mip_view && !base_level_only) ? casted->mip_view : casted->texture.view,
            casted->mip_view ? vkutil::ImageLayout::ColorAttachmentReadWrite : vkutil::ImageLayout::SampledImage,
            casted->texture.format,
            (casted->mip_view != nullptr) && !base_level_only,
            is_typeless_cast && !info.has_phase_view,
            cast_phase_hi
        };
    } else {
        // the renderpass external dependencies should take care of the barrier
        const bool use_alternate = swizzle != info.swizzle || vk_format != info.texture.format;
        TextureLookupResult result = sample_whole_surface(use_alternate, vkutil::color_to_texture_swizzle(info.swizzle, swizzle));
        if (use_alternate)
            result.layout = vkutil::ImageLayout::ColorAttachmentReadWrite;
        return result;
    }
}

void VKSurfaceCache::set_stencil_address(MemState &mem, DepthStencilSurfaceCacheInfo &info, Ptr<void> stencil_data) {
    if (info.surface.stencil_data == stencil_data)
        return;

    // This image may have the only copy of the stencil at the old address, and another one of that at the new address
    release_samples(state, mem, info.surface.stencil_data.address(), SamplesKind::Stencil);
    release_samples(state, mem, stencil_data.address(), SamplesKind::Stencil);
    stencil_address_lookup.erase({ &mem, info.surface.stencil_data.address() });
    info.surface.stencil_data = stencil_data;
    if (!stencil_data)
        return;
    DepthStencilSurfaceCacheInfo *&owner = stencil_address_lookup[{ &mem, stencil_data.address() }];
    if (owner)
        owner->surface.stencil_data.reset();
    owner = &info;
}

bool VKSurfaceCache::begin_ds_scene_depth_check(MemState &mem, const SceGxmDepthStencilSurface &depth_stencil, bool this_scene_stores, Address scene_color_addr) {
    const auto &lookup = depth_stencil.depth_data ? depth_address_lookup : stencil_address_lookup;
    const Address address = depth_stencil.depth_data ? depth_stencil.depth_data.address() : depth_stencil.stencil_data.address();
    const auto it = lookup.find({ &mem, address });
    PendingDepthScene &pending = pending_ds_scenes[&mem];
    pending.surface = it == lookup.end() ? nullptr : it->second;
    pending.stores = this_scene_stores;
    pending.color_address = scene_color_addr;
    if (!pending.surface)
        return true;

    const bool continuation = pending.surface->last_scene_color_addr == scene_color_addr;
    pending.surface->last_scene_color_addr = scene_color_addr;
    return pending.surface->depth_content_stored || continuation;
}

void VKSurfaceCache::resolve_ds_scene_end(MemState &mem, bool scene_wrote_depth) {
    const auto it = pending_ds_scenes.find(&mem);
    if (it == pending_ds_scenes.end())
        return;
    if (it->second.surface && scene_wrote_depth)
        it->second.surface->depth_content_stored = it->second.stores;
    pending_ds_scenes.erase(it);
}

SurfaceRetrieveResult VKSurfaceCache::retrieve_depth_stencil_for_framebuffer(MemState &mem, const VKRenderTarget &render_target, SceGxmDepthStencilSurface *depth_stencil, const uint32_t width, const uint32_t height) {
    const SurfaceTiling tiling = (depth_stencil->get_type() == SCE_GXM_DEPTH_STENCIL_SURFACE_LINEAR) ? SurfaceTiling::Linear : SurfaceTiling::Tiled;
    const bool is_stencil_only = depth_stencil->depth_data.address() == 0;
    DepthStencilSurfaceCacheInfo *cached_info = nullptr;

    if (!is_stencil_only) {
        auto it = depth_address_lookup.find({ &mem, depth_stencil->depth_data.address() });
        if (it != depth_address_lookup.end())
            cached_info = it->second;
    } else {
        auto it = stencil_address_lookup.find({ &mem, depth_stencil->stencil_data.address() });
        if (it != stencil_address_lookup.end())
            cached_info = it->second;
    }

    if (cached_info)
        pending_ds_scenes[&mem].surface = cached_info;
    if (cached_info != nullptr) {
        // this the most recently used depth-stencil surface
        ds_surface_queue.set_as_mru(cached_info);

        bool need_remake = cached_info->texture.width < width
            || cached_info->texture.height < height
            || cached_info->stride_samples != depth_stencil->get_stride()
            || cached_info->tiling != tiling;

        if (!need_remake) {
            if (!is_stencil_only) {
                // The same depth can come with stencil at another address
                set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);
            } else if (depth_stencil->force_load && !(state.surface_state(mem)->surface_writes.can_load_stencil() && state.surface_state(mem)->surface_writes.has_samples_in_memory(cached_info->surface.depth_data.address(), SamplesKind::Depth))) {
                store_skipped_samples(state, mem, cached_info->surface.depth_data.address());
            } else { // The scene can replace the depth of the image too
                release_samples(state, mem, cached_info->surface.depth_data.address(), SamplesKind::Depth);
            }
            return {
                cached_info->texture.view,
                &cached_info->texture
            };
        }
    } else {
        // retrieve a new depth stencil
        cached_info = ds_surface_queue.get_lru();
    }

    if (cached_info->texture.image) {
        // The image may be the only copy of its last scene
        release_samples(state, *cached_info->address_space, cached_info->surface.depth_data.address(), SamplesKind::Depth);
        release_samples(state, *cached_info->address_space, cached_info->surface.stencil_data.address(), SamplesKind::Stencil);
    }

    // erase it if it was used previously
    if (cached_info->surface.depth_data)
        depth_address_lookup.erase({ cached_info->address_space, cached_info->surface.depth_data.address() });
    if (cached_info->surface.stencil_data)
        stencil_address_lookup.erase({ cached_info->address_space, cached_info->surface.stencil_data.address() });
    if (cached_info->texture.image)
        destroy_surface(*cached_info);

    // update the lookup info
    ds_surface_queue.set_as_mru(cached_info);
    cached_info->surface = *depth_stencil;
    cached_info->surface.stencil_data.reset();
    cached_info->address_space = &mem;
    if (depth_stencil->depth_data)
        depth_address_lookup[{ &mem, depth_stencil->depth_data.address() }] = cached_info;
    set_stencil_address(mem, *cached_info, depth_stencil->stencil_data);

    cached_info->multisample_mode = render_target.multisample_mode;
    cached_info->stride_samples = depth_stencil->get_stride();
    cached_info->tiling = tiling;
    cached_info->depth_content_stored = true;
    cached_info->last_scene_color_addr = pending_ds_scenes[&mem].color_address;
    pending_ds_scenes[&mem].surface = cached_info;

    vkutil::Image &image = cached_info->texture;

    // use prerender cmd in case we read from the depth buffer (although I really doubt this could happen)
    VKContext *context = reinterpret_cast<VKContext *>(state.context);
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;

    image.width = width;
    image.height = height;
    image.format = state.deep_stencil_use;
    image.layout = vkutil::ImageLayout::Undefined;
    image.init_image(vk::ImageUsageFlagBits::eDepthStencilAttachment | vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled);

    image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    vk::ClearDepthStencilValue clear_value{
        .depth = depth_stencil->background_depth,
        .stencil = depth_stencil->stencil
    };
    cmd_buffer.clearDepthStencilImage(image.image, vk::ImageLayout::eTransferDstOptimal, clear_value, vkutil::ds_subresource_range);
    image.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);

    return {
        image.view,
        &image
    };
}

std::optional<TextureLookupResult> VKSurfaceCache::retrieve_depth_stencil_as_texture(MemState &mem, const SceGxmTexture &texture, TextureViewport *texture_viewport) {
    if (texture.texture_type() == SCE_GXM_TEXTURE_CUBE || texture.texture_type() == SCE_GXM_TEXTURE_CUBE_ARBITRARY)
        return std::nullopt;

    SceGxmTextureBaseFormat base_format = gxm::get_base_format(gxm::get_format(texture));
    SamplesKind kind = SamplesKind::Depth;
    uint32_t bytes_per_sample = 4;
    switch (base_format) {
        // 8bit stencil
    case SCE_GXM_TEXTURE_BASE_FORMAT_U8:
    case SCE_GXM_TEXTURE_BASE_FORMAT_S8:
        bytes_per_sample = 1;
        kind = SamplesKind::Stencil;
        break;
    case SCE_GXM_TEXTURE_BASE_FORMAT_U16:
        bytes_per_sample = 2;
        [[fallthrough]];
    case SCE_GXM_TEXTURE_BASE_FORMAT_X8U24:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32:
    case SCE_GXM_TEXTURE_BASE_FORMAT_F32M:
        break;
    default:
        return std::nullopt;
    }
    int32_t memory_width = gxm::get_width(texture);
    int32_t memory_height = gxm::get_height(texture);

    SurfaceTiling tiling;
    uint32_t stride_samples;

    switch (texture.texture_type()) {
    case SCE_GXM_TEXTURE_LINEAR:
        tiling = SurfaceTiling::Linear;
        stride_samples = align(memory_width, 8);
        break;
    case SCE_GXM_TEXTURE_LINEAR_STRIDED:
        tiling = SurfaceTiling::Linear;
        stride_samples = (gxm::get_stride_in_bytes(texture) * 8) / gxm::bits_per_pixel(base_format);
        break;
    case SCE_GXM_TEXTURE_TILED:
        tiling = SurfaceTiling::Tiled;
        stride_samples = align(memory_width, 32);
        break;
    default:
        // a depth/stencil is never swizzled
        return std::nullopt;
    }

    if (stride_samples % 32 != 0)
        // a depth/stencil always has a stride which is a multiple of the tile size
        return std::nullopt;

    // take upscaling into account
    uint32_t width = static_cast<uint32_t>(memory_width * state.res_multiplier);
    uint32_t height = static_cast<uint32_t>(memory_height * state.res_multiplier);
    const uint64_t total_bytes = uint64_t{ bytes_per_sample } * stride_samples * memory_height;

    const uint32_t address = texture.data_addr << 2;
    // The closest surface that starts at or below the texture
    const auto &surfaces = kind == SamplesKind::Depth ? depth_address_lookup : stencil_address_lookup;
    auto it = surfaces.upper_bound({ &mem, address });
    if (it == surfaces.begin() || std::prev(it)->first.address_space != &mem)
        return std::nullopt;
    --it;
    const uint32_t surface_address = it->first.address;
    DepthStencilSurfaceCacheInfo &cached_info = *it->second;
    if (tiling != cached_info.tiling || stride_samples != cached_info.stride_samples)
        return std::nullopt;

    // The image has the size of an upscaled render target, and memory has every sample of its pixels
    const SceGxmMultisampleMode multisample_mode = state.surface_state(mem)->surface_writes.get_multisample_mode(surface_address, kind);
    const int32_t samples_x = multisample_mode == SCE_GXM_MULTISAMPLE_4X ? 2 : 1;
    const int32_t samples_y = multisample_mode == SCE_GXM_MULTISAMPLE_NONE ? 1 : 2;
    const int32_t surface_width = static_cast<int32_t>(cached_info.texture.width / state.res_multiplier) * samples_x;
    const int32_t surface_height = static_cast<int32_t>(cached_info.texture.height / state.res_multiplier) * samples_y;
    width /= samples_x;
    height /= samples_y;

    // the texture must be contained entirely in the surface
    const uint32_t allocated_rows = tiling == SurfaceTiling::Tiled ? align(static_cast<uint32_t>(surface_height), 32U) : static_cast<uint32_t>(surface_height);
    uint64_t surface_bytes = uint64_t{ stride_samples } * allocated_rows;
    // note: we don't support sampling the stencil from a D24S8 depth-stencil
    // so we can assume any stencil uses only 1 byte per sample
    if (kind == SamplesKind::Depth)
        surface_bytes *= cached_info.surface.get_format() == SCE_GXM_DEPTH_STENCIL_FORMAT_D16 ? 2 : 4;
    if (uint64_t{ address } + total_bytes > uint64_t{ surface_address } + surface_bytes)
        return std::nullopt;

    // we sample from it, set the surface as most recently used
    ds_surface_queue.set_as_mru(&cached_info);

    const bool is_stencil = kind == SamplesKind::Stencil;

    const uint32_t delta_samples = (address - surface_address) / bytes_per_sample;
    uint32_t delta_col_samples = delta_samples % stride_samples;
    uint32_t delta_row_samples = delta_samples / stride_samples;

    if (delta_col_samples * state.res_multiplier >= cached_info.texture.width
        || delta_row_samples * state.res_multiplier >= cached_info.texture.height) {
        LOG_WARN_ONCE("Depth/stencil texture begins outside the rendered surface, using guest memory");
        return std::nullopt;
    }

    vk::ImageView ds_attachment = reinterpret_cast<VKContext *>(state.context)->current_ds_view;
    const bool reading_ds_attachment = cached_info.texture.view == ds_attachment;
    const bool same_dimension = memory_width == surface_width
        && memory_height == surface_height
        && delta_col_samples == 0
        && delta_row_samples == 0;

    if (!reading_ds_attachment && (state.features.use_texture_viewport || same_dimension)) {
        // we can just sample from the surface itself

        // we must create a new read-only view if it is not already present
        vk::ImageView &img_view = is_stencil ? cached_info.stencil_view : cached_info.depth_view;
        if (!img_view) {
            vk::ImageSubresourceRange range = vkutil::ds_subresource_range;
            range.aspectMask = is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
            vk::ImageViewCreateInfo view_info{
                .image = cached_info.texture.image,
                .viewType = vk::ImageViewType::e2D,
                .format = state.deep_stencil_use,
                .components = {},
                .subresourceRange = range
            };
            img_view = state.device.createImageView(view_info);
        }

        const float inv_surface_width = 1 / static_cast<float>(surface_width);
        const float inv_surface_height = 1 / static_cast<float>(surface_height);
        if (state.features.use_texture_viewport) {
            texture_viewport->offset = {
                delta_col_samples * inv_surface_width,
                delta_row_samples * inv_surface_height
            };
            texture_viewport->ratio = {
                memory_width * inv_surface_width,
                memory_height * inv_surface_height
            };
        }

        return TextureLookupResult{
            img_view,
            vkutil::ImageLayout::DepthStencilReadOnly,
            state.deep_stencil_use
        };
    }

    const uint64_t scene_timestamp = reinterpret_cast<VKContext *>(state.context)->scene_timestamp;

    int read_surface_idx = -1;
    for (int i = 0; i < cached_info.read_surfaces.size(); i++) {
        auto &read_surface = cached_info.read_surfaces[i];
        if (read_surface.depth_view.width == width
            && read_surface.depth_view.height == height
            && read_surface.delta_row == delta_row_samples
            && read_surface.delta_col == delta_col_samples) {
            read_surface_idx = i;
            break;
        }
    }

    if (read_surface_idx == -1) {
        // no compatible read surface found

        DepthSurfaceView read_only{
            .depth_view = vkutil::Image(width, height, state.deep_stencil_use),
            .scene_timestamp = 0,
            .delta_col = delta_col_samples,
            .delta_row = delta_row_samples,
        };
        read_only.depth_view.init_image(vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
        // we want a texture view with only the depth or stencil aspect bit
        // TODO: not efficient
        state.device.destroy(read_only.depth_view.view);
        read_only.depth_view.view = nullptr;

        read_surface_idx = cached_info.read_surfaces.size();
        cached_info.read_surfaces.emplace_back(std::move(read_only));
    }

    DepthSurfaceView &read_only = cached_info.read_surfaces[read_surface_idx];
    vkutil::Image &img_view = is_stencil ? read_only.stencil_view : read_only.depth_view;

    if (!img_view.view) {
        vk::ImageSubresourceRange range = vkutil::ds_subresource_range;
        range.aspectMask = is_stencil ? vk::ImageAspectFlagBits::eStencil : vk::ImageAspectFlagBits::eDepth;
        vk::ImageViewCreateInfo view_info{
            .image = read_only.depth_view.image,
            .viewType = vk::ImageViewType::e2D,
            .format = state.deep_stencil_use,
            .components = {},
            .subresourceRange = range
        };
        img_view.view = state.device.createImageView(view_info);
        img_view.layout = vkutil::ImageLayout::SampledImage;
    }

    // An active attachment may have changed since the previous snapshot in this scene.
    if (read_only.scene_timestamp == scene_timestamp && !reading_ds_attachment)
        return TextureLookupResult{
            img_view.view,
            img_view.layout,
            img_view.format
        };

    read_only.scene_timestamp = scene_timestamp;

    // Order a feedback snapshot after the draws that produced its source.
    VKContext *context = reinterpret_cast<VKContext *>(state.context);
    if (reading_ds_attachment && context->has_recorded_render_pass) {
        context->stop_recording(false);
        context->start_recording();
    }
    vk::CommandBuffer cmd_buffer = context->prerender_cmd;

    delta_row_samples *= state.res_multiplier;
    delta_col_samples *= state.res_multiplier;

    read_only.depth_view.transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);

    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
    vk::ImageSubresourceLayers layers = vkutil::color_subresource_layer;
    layers.aspectMask = vk::ImageAspectFlagBits::eDepth | vk::ImageAspectFlagBits::eStencil;
    vk::ImageCopy image_copy{
        .srcSubresource = layers,
        .srcOffset = { static_cast<int>(delta_col_samples), static_cast<int>(delta_row_samples), 0 },
        .dstSubresource = layers,
        .dstOffset = { 0, 0, 0 },
        .extent = { std::min(width, cached_info.texture.width - delta_col_samples), std::min(height, cached_info.texture.height - delta_row_samples), 1U }
    };
    cmd_buffer.copyImage(cached_info.texture.image, vk::ImageLayout::eTransferSrcOptimal, read_only.depth_view.image, vk::ImageLayout::eTransferDstOptimal, image_copy);

    // transition back
    cached_info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    read_only.depth_view.transition_to(cmd_buffer, vkutil::ImageLayout::SampledImage, vkutil::ds_subresource_range);

    return TextureLookupResult{
        img_view.view,
        img_view.layout,
        img_view.format
    };
}

static Framebuffer empty_framebuffer{};

Framebuffer &VKSurfaceCache::retrieve_framebuffer_handle(MemState &mem, VKRenderTarget *render_target, SceGxmColorSurface *color, SceGxmDepthStencilSurface *depth_stencil,
    vk::RenderPass standard_render_pass, vk::RenderPass interlock_render_pass, vk::ImageView &color_view, vk::ImageView &ds_view) {
    if (!render_target) {
        LOG_ERROR("Unable to retrieve framebuffer with no active render target!");
        return empty_framebuffer;
    }

    if (!color && !depth_stencil)
        LOG_INFO_ONCE("Using transient attachments for a scene without color or depth/stencil backing");

    // might get modified by retrieve_color_surface_for_framebuffer
    state.pipeline_cache.can_use_deferred_compilation = true;

    // First retrieve separately the color surface and ds surface
    SurfaceRetrieveResult color_result;
    SurfaceRetrieveResult ds_result;

    if (color) {
        color_result = retrieve_color_surface_for_framebuffer(mem, color);
    } else {
        // no cached surface is written by this scene
        rendered_surface = nullptr;
        color_result.view = render_target->color.view;
        color_result.base_image = &render_target->color;
    }

    if (depth_stencil) {
        ds_result = retrieve_depth_stencil_for_framebuffer(mem, *render_target, depth_stencil, render_target->width, render_target->height);
    } else {
        ds_result.view = render_target->depthstencil.view;
        ds_result.base_image = &render_target->depthstencil;
    }

    color_view = color_result.view;
    ds_view = ds_result.view;

    std::pair<vk::ImageView, vk::ImageView> key = { color_view, ds_view };
    auto it = framebuffer_array.find(key);

    if (it != framebuffer_array.end()) {
        // we already created a framebuffer for this pair
        return it->second;
    }

    // make the framebuffer as big as possible
    const uint32_t framebuffer_width = std::min(color_result.base_image->width, ds_result.base_image->width);
    const uint32_t framebuffer_height = std::min(color_result.base_image->height, ds_result.base_image->height);

    vk::FramebufferCreateInfo fb_info{
        .renderPass = standard_render_pass,
        .width = framebuffer_width,
        .height = framebuffer_height,
        .layers = 1
    };
    const auto raw = color_result.color_surface ? color_result.color_surface->raw_image.get() : nullptr;
    vk::ImageView attachments[] = { color_result.view, raw ? raw->view : ds_result.view, ds_result.view };
    fb_info.setAttachments(attachments);
    fb_info.attachmentCount = raw ? 3 : 2;
    vk::Framebuffer fb_standard = state.device.createFramebuffer(fb_info);

    vk::Framebuffer fb_interlock = nullptr;
    vk::ImageView storage_color_view;
    if (state.features.support_shader_interlock) {
        // we also need to create the framebuffer for shader interlock
        fb_info.renderPass = interlock_render_pass;
        fb_info.pAttachments = &attachments[2];
        fb_info.attachmentCount = 1;
        fb_interlock = state.device.createFramebuffer(fb_info);

        if (color && color->gamma && gxm::get_base_format(color->colorFormat) == SCE_GXM_COLOR_BASE_FORMAT_U8U8U8U8) {
            // Storage accesses use UNORM; the interlock shader handles gamma conversion.
            const vk::ImageViewCreateInfo view_info{
                .image = color_result.base_image->image,
                .viewType = vk::ImageViewType::e2D,
                .format = vk::Format::eR8G8B8A8Unorm,
                .components = vkutil::default_comp_mapping,
                .subresourceRange = vkutil::color_subresource_range
            };
            storage_color_view = state.device.createImageView(view_info);
        }
    }

    return (framebuffer_array[key] = { fb_standard, fb_interlock, color_result.base_image, storage_color_view, { framebuffer_width, framebuffer_height }, color_result.color_surface });
}

bool VKSurfaceCache::has_newer_overlapping_surface(const ColorSurfaceCacheInfo &surface) const {
    const uint64_t begin = surface.data.address();
    const uint64_t end = begin + surface.total_bytes;
    for (const auto &[base, info] : color_address_lookup) {
        if (base.address_space == surface.address_space && info != &surface && base.address<end &&static_cast<uint64_t>(base.address) + info->total_bytes> begin
            && info->last_scene_rendered > surface.last_scene_rendered)
            return true;
    }
    return false;
}

vkutil::Image &VKSurfaceCache::prepare_blit_image(vk::CommandBuffer cmd_buffer, ColorSurfaceCacheInfo &info, vk::Format format) {
    if (info.blit_image && info.blit_image->format != format) {
        state.frame().destroy_queue.add_image(*info.blit_image);
        info.blit_image.reset();
    }
    if (!info.blit_image) {
        info.blit_image = std::make_unique<vkutil::Image>();
        info.blit_image->format = format;
        info.blit_image->width = info.original_width;
        info.blit_image->height = info.original_height;
        info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
        info.blit_image->transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst);
    } else {
        info.blit_image->transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst);
    }
    return *info.blit_image;
}

std::unique_ptr<ReadbackBuffer> VKSurfaceCache::take_readback_buffer(size_t size) {
    if (std::unique_ptr<ReadbackBuffer> buffer = state.readback_buffers.take(size))
        return buffer;
    auto readback = std::make_unique<VKReadbackBuffer>();
    readback->capacity = size;
    readback->buffer = vkutil::Buffer(size);
    readback->buffer.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_readback_alloc);
    return readback;
}

bool VKSurfaceCache::load_color_surface(MemState &mem, ColorSurfaceCacheInfo &info, const SurfaceDesc &surface) {
    const HostPixels pixels = get_host_pixels(info);
    if (!can_store_color_surface(surface.format, pixels))
        return false;

    const auto guest_pixels = read_surface_memory(mem, surface);
    if (!guest_pixels)
        return false;
    const uint32_t row_bytes = surface.width * host_bytes_per_pixel(info.format, pixels);
    TextureStagingBuffer &staging = state.texture_cache.take_staging_buffer(row_bytes * surface.height);
    renderer::load_color_surface(surface, guest_pixels->data(), pixels,
        static_cast<uint8_t *>(staging.buffer.mapped_data) + staging.used_so_far, row_bytes, { 0, 0, surface.width, surface.height });
    vk::BufferImageCopy copy{
        .bufferOffset = staging.used_so_far,
        .bufferRowLength = surface.width,
        .bufferImageHeight = surface.height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageExtent = { surface.width, surface.height, 1 }
    };
    staging.used_so_far += row_bytes * surface.height;

    const vk::CommandBuffer cmd_buffer = static_cast<VKContext *>(state.context)->prerender_cmd;
    // The scenes before are done with the image
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer, {}, drawn, {}, {});

    if (state.res_multiplier == 1.0f) {
        cmd_buffer.copyBufferToImage(staging.buffer.buffer, info.texture.image, vk::ImageLayout::eGeneral, copy);
    } else {
        vkutil::Image &blit_image = prepare_blit_image(cmd_buffer, info, info.texture.format);
        cmd_buffer.copyBufferToImage(staging.buffer.buffer, blit_image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);

        const int32_t width = static_cast<int32_t>(surface.width);
        const int32_t height = static_cast<int32_t>(surface.height);
        const vk::ImageBlit blit{
            .srcSubresource = vkutil::color_subresource_layer,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ width, height, 1 } },
            .dstSubresource = vkutil::color_subresource_layer,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width * state.res_multiplier), static_cast<int32_t>(height * state.res_multiplier), 1 } },
        };
        cmd_buffer.blitImage(blit_image.image, vk::ImageLayout::eTransferSrcOptimal, info.texture.image, vk::ImageLayout::eGeneral, blit, vk::Filter::eNearest);
    }

    const vk::MemoryBarrier loaded{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands, {}, loaded, {}, {});
    info.raw_image_valid = false;

    // The pixels have the component order of this scene now. The textures cast from the image have the old pixels and order.
    info.swizzle = color::translate_swizzle(surface.format);
    info.mipmap_scene = 0;
    destroy_casted_textures(info);
    return true;
}

void VKSurfaceCache::start_color_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store) {
    // prepare_color_store() found it
    ColorSurfaceCacheInfo &surface = *color_address_lookup.find({ store.mem, store.surface.address })->second;

    const bool use_raw = surface.raw_image_valid && surface.raw_image && store.pixels == HostPixels::Guest;
    if (use_raw)
        surface.raw_image->transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);
    vk::Image image_to_copy = use_raw ? surface.raw_image->image : surface.texture.image;
    vk::ImageLayout image_layout = use_raw ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eGeneral;

    // The draws, through the attachment or as a storage image with shader interlock, are done before the blit or the copy reads the surface
    const vk::MemoryBarrier stored{
        .srcAccessMask = vk::AccessFlagBits::eColorAttachmentWrite | vk::AccessFlagBits::eShaderWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput | vk::PipelineStageFlagBits::eFragmentShader, vk::PipelineStageFlagBits::eTransfer,
        {}, stored, {}, {});

    // The surface can be smaller than the image it is kept in
    const uint32_t width = std::min<uint32_t>(store.surface.width, surface.original_width);
    const uint32_t height = std::min<uint32_t>(store.surface.height, surface.original_height);

    if (state.res_multiplier != 1.0f) {
        // scale back the image using a blit command first
        vkutil::Image &blit_image = prepare_blit_image(cmd_buffer, surface, use_raw ? surface.raw_image->format : surface.texture.format);

        vk::ImageBlit blit{
            .srcSubresource = vkutil::color_subresource_layer,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width * state.res_multiplier), static_cast<int32_t>(height * state.res_multiplier), 1 } },
            .dstSubresource = vkutil::color_subresource_layer,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(width), static_cast<int32_t>(height), 1 } },
        };
        const bool linear_supported = static_cast<bool>(state.physical_device.getFormatProperties(blit_image.format).optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImageFilterLinear);
        cmd_buffer.blitImage(image_to_copy, image_layout, blit_image.image, vk::ImageLayout::eTransferDstOptimal, blit, linear_supported && !use_raw ? vk::Filter::eLinear : vk::Filter::eNearest);

        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc);
        image_to_copy = blit_image.image;
        image_layout = vk::ImageLayout::eTransferSrcOptimal;
    }

    const uint32_t pixel_bytes = host_bytes_per_pixel(surface.format, store.pixels);

    const auto copy_to_buffer = [&](vk::Buffer buffer, uint32_t offset, uint32_t row_pixels) {
        const vk::BufferImageCopy copy{
            .bufferOffset = offset,
            .bufferRowLength = row_pixels,
            .bufferImageHeight = store.surface.height,
            .imageSubresource = vkutil::color_subresource_layer,
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { width, height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image_to_copy, image_layout, buffer, copy);
    };

    vk::Buffer mapping;
    uint32_t offset = 0;
    // The GPU must not write to the memory before the queued work that uses it. With the DoubleBuffer method, a queued transfer
    // may read an earlier store, whose pixels are still in the copy of the memory.
    const bool can_write_mapping = !state.completions.cpu_uses(store.surface.address, store.surface.end());
    if (is_stored_as_is(store.surface, store.pixels) && state.features.enable_memory_mapping && can_write_mapping && width && height) {
        const uint64_t copy_size = (uint64_t{ height - 1 } * store.surface.stride + width) * pixel_bytes;
        std::tie(mapping, offset) = state.get_matching_mapping(*store.mem, Ptr<void>(store.surface.address), copy_size);
    }

    // The GPU writes to the memory the guest mapped, or to its copy with the DoubleBuffer method
    if (mapping)
        copy_to_buffer(mapping, offset, store.surface.stride);

    // The CPU doesn't read the DoubleBuffer copy, which is usually uncached video memory: a 960x544 surface takes it 20 ms
    if (!mapping || state.mapping_method == MappingMethod::DoubleBuffer) {
        const uint32_t row_pixels = mapping ? store.surface.stride : store.surface.width;
        store.row_bytes = row_pixels * pixel_bytes;
        const size_t size = static_cast<size_t>(store.row_bytes) * store.surface.height;
        store.buffer = take_readback_buffer(size);
        copy_to_buffer(static_cast<const VKReadbackBuffer &>(*store.buffer).buffer.buffer, 0, row_pixels);
    }

    if (use_raw)
        surface.raw_image->transition_to(cmd_buffer, vkutil::ImageLayout::ColorAttachmentReadWrite);
    // The copy is done before anything uses the surface or the buffer again: the next draws, copies, reads of the memory as vertices or indices, and the CPU
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, copied, {}, {});
}

std::optional<SurfaceStore> VKSurfaceCache::prepare_color_store(MemState &mem, const SurfaceDesc &surface) {
    const auto it = color_address_lookup.find({ &mem, surface.address });
    if (it == color_address_lookup.end() || it->second->format != gxm::get_base_format(surface.format))
        return std::nullopt;

    const HostPixels pixels = get_host_pixels(*it->second);
    if (!can_store_color_surface(surface.format, pixels))
        return std::nullopt;

    auto &writes = state.surface_state(mem)->surface_writes;
    writes.mark_stored(surface);
    return SurfaceStore{ .surface = surface, .mem = &mem, .pixels = pixels, .tracking = writes.get_tracking(surface.address) };
}

DepthStencilSurfaceCacheInfo *VKSurfaceCache::find_samples(MemState &mem, const SurfaceDesc &surface) const {
    const auto &lookup = surface.has_depth() ? depth_address_lookup : stencil_address_lookup;
    const auto it = lookup.find({ &mem, surface.address });
    return it == lookup.end() ? nullptr : it->second;
}

std::optional<SurfaceStore> VKSurfaceCache::prepare_samples_store(MemState &mem, const SurfaceDesc &surface) {
    if (!find_samples(mem, surface))
        return std::nullopt;

    return SurfaceStore{ .surface = surface, .mem = &mem, .tracking = state.surface_state(mem)->surface_writes.get_samples_tracking(surface) };
}

vkutil::Image &VKSurfaceCache::prepare_samples_blit_image(vk::CommandBuffer cmd_buffer, DepthStencilSurfaceCacheInfo &info) {
    if (!info.blit_image) {
        // The size of the image was rounded down, this fits every surface it can be for
        info.blit_image = std::make_unique<vkutil::Image>(static_cast<uint32_t>(std::ceil((info.texture.width + 1) / state.res_multiplier)),
            static_cast<uint32_t>(std::ceil((info.texture.height + 1) / state.res_multiplier)), info.texture.format);
        info.blit_image->init_image(vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst);
    }
    info.blit_image->transition_to_discard(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    return *info.blit_image;
}

void VKSurfaceCache::start_samples_store(vk::CommandBuffer cmd_buffer, SurfaceStore &store) {
    const SurfaceDesc &surface = store.surface;
    // prepare_samples_store() found it
    DepthStencilSurfaceCacheInfo &info = *find_samples(*store.mem, surface);
    vkutil::Image *image = &info.texture;

    // The draws are done before the blit or the copy reads the samples
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eDepthStencilAttachmentWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eEarlyFragmentTests | vk::PipelineStageFlagBits::eLateFragmentTests, vk::PipelineStageFlagBits::eAllCommands, {}, drawn, {}, {});
    info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);

    if (state.res_multiplier != 1.0f) {
        vkutil::Image &blit_image = prepare_samples_blit_image(cmd_buffer, info);
        const vk::ImageSubresourceLayers layers{ vkutil::ds_subresource_range.aspectMask, 0, 0, 1 };
        const vk::ImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width * state.res_multiplier), static_cast<int32_t>(surface.height * state.res_multiplier), 1 } },
            .dstSubresource = layers,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(surface.width), static_cast<int32_t>(surface.height), 1 } },
        };
        cmd_buffer.blitImage(info.texture.image, vk::ImageLayout::eTransferSrcOptimal, blit_image.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
        blit_image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
        image = &blit_image;
    }

    store.buffer = take_readback_buffer(host_samples_size(surface));
    const vk::Buffer buffer = static_cast<const VKReadbackBuffer &>(*store.buffer).buffer.buffer;
    if (surface.has_depth()) {
        const vk::BufferImageCopy copy{
            .bufferRowLength = surface.width,
            .imageSubresource = { vk::ImageAspectFlagBits::eDepth, 0, 0, 1 },
            .imageExtent = { surface.width, surface.height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image->image, vk::ImageLayout::eTransferSrcOptimal, buffer, copy);
    }
    if (surface.has_stencil()) {
        const vk::BufferImageCopy copy{
            .bufferOffset = host_stencil_offset(surface),
            .bufferRowLength = host_stencil_row_bytes(surface),
            .imageSubresource = { vk::ImageAspectFlagBits::eStencil, 0, 0, 1 },
            .imageExtent = { surface.width, surface.height, 1 }
        };
        cmd_buffer.copyImageToBuffer(image->image, vk::ImageLayout::eTransferSrcOptimal, buffer, copy);
    }

    info.texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    // The copy is done before the next draws use the image and the CPU reads the buffer
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite | vk::AccessFlagBits::eHostRead,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands | vk::PipelineStageFlagBits::eHost, {}, copied, {}, {});
}

void VKSurfaceCache::load_samples(MemState &mem, const DepthStencilDesc &loaded, const SceGxmDepthStencilSurface &surface) {
    // Both have the same size and are in the same image
    const SurfaceDesc &first = loaded[0] ? *loaded[0] : *loaded[1];
    const std::optional<SurfaceDesc> depth = describe_depth(surface, first.width, first.height);
    DepthStencilSurfaceCacheInfo *info = find_samples(mem, depth ? *depth : *describe_stencil(surface, first.width, first.height));
    if (!info)
        return;

    std::array<std::optional<std::vector<uint8_t>>, 2> guest_samples;
    for (size_t i = 0; i < loaded.size(); ++i) {
        if (!loaded[i])
            continue;
        guest_samples[i] = read_surface_memory(mem, *loaded[i]);
        if (!guest_samples[i])
            return;
    }

    const vk::CommandBuffer cmd_buffer = static_cast<VKContext *>(state.context)->prerender_cmd;
    // The scenes before are done with the image
    const vk::MemoryBarrier drawn{
        .srcAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, drawn, {}, {});
    info->texture.transition_to(cmd_buffer, vkutil::ImageLayout::TransferDst, vkutil::ds_subresource_range);
    vk::ImageSubresourceLayers layers{ vkutil::ds_subresource_range.aspectMask, 0, 0, 1 };
    vk::ImageSubresourceRange missing = vkutil::ds_subresource_range;
    missing.aspectMask = {};
    if (!loaded[0]) {
        // Depth of other scenes that only the image has stays in it when the scene has none
        if (depth || state.surface_state(mem)->surface_writes.has_samples_in_memory(info->surface.depth_data.address(), SamplesKind::Depth))
            missing.aspectMask |= vk::ImageAspectFlagBits::eDepth;
        else
            layers.aspectMask = vk::ImageAspectFlagBits::eStencil;
    }
    if (!loaded[1] && !loaded[0]->has_stencil())
        missing.aspectMask |= vk::ImageAspectFlagBits::eStencil;
    // A clear is always for the whole image, and the rest of the image of the surface stays as it is
    const bool scaled = state.res_multiplier != 1.0f;
    const bool temporary = scaled || missing.aspectMask;
    vkutil::Image &image = temporary ? prepare_samples_blit_image(cmd_buffer, *info) : info->texture;
    if (missing.aspectMask) {
        const vk::ClearDepthStencilValue background_value{ surface.background_depth, surface.stencil };
        cmd_buffer.clearDepthStencilImage(image.image, vk::ImageLayout::eTransferDstOptimal, background_value, missing);
    }

    for (size_t i = 0; i < loaded.size(); ++i) {
        const std::optional<SurfaceDesc> &samples = loaded[i];
        if (!samples)
            continue;
        const uint32_t size = host_samples_size(*samples);
        TextureStagingBuffer &staging = state.texture_cache.take_staging_buffer(size);
        load_depth_stencil(*samples, guest_samples[i]->data(), static_cast<uint8_t *>(staging.buffer.mapped_data) + staging.used_so_far);
        if (samples->has_depth()) {
            const vk::BufferImageCopy copy{
                .bufferOffset = staging.used_so_far,
                .bufferRowLength = samples->width,
                .imageSubresource = { vk::ImageAspectFlagBits::eDepth, 0, 0, 1 },
                .imageExtent = { first.width, first.height, 1 }
            };
            cmd_buffer.copyBufferToImage(staging.buffer.buffer, image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        }
        // Stencil in memory of its own is used instead of the one next to the depth
        if (samples->has_stencil() && !(samples->has_depth() && loaded[1])) {
            const vk::BufferImageCopy copy{
                .bufferOffset = staging.used_so_far + host_stencil_offset(*samples),
                .bufferRowLength = host_stencil_row_bytes(*samples),
                .imageSubresource = { vk::ImageAspectFlagBits::eStencil, 0, 0, 1 },
                .imageExtent = { first.width, first.height, 1 }
            };
            cmd_buffer.copyBufferToImage(staging.buffer.buffer, image.image, vk::ImageLayout::eTransferDstOptimal, copy);
        }
        staging.used_so_far += size;
    }

    if (temporary)
        image.transition_to(cmd_buffer, vkutil::ImageLayout::TransferSrc, vkutil::ds_subresource_range);
    if (temporary && !scaled) {
        // Not every GPU can blit depth
        const vk::ImageCopy copy{
            .srcSubresource = layers,
            .dstSubresource = layers,
            .extent = { first.width, first.height, 1 }
        };
        cmd_buffer.copyImage(image.image, vk::ImageLayout::eTransferSrcOptimal, info->texture.image, vk::ImageLayout::eTransferDstOptimal, copy);
    } else if (scaled) {
        const vk::ImageBlit blit{
            .srcSubresource = layers,
            .srcOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(first.width), static_cast<int32_t>(first.height), 1 } },
            .dstSubresource = layers,
            .dstOffsets = std::array<vk::Offset3D, 2>{ vk::Offset3D{ 0, 0, 0 }, vk::Offset3D{ static_cast<int32_t>(first.width * state.res_multiplier), static_cast<int32_t>(first.height * state.res_multiplier), 1 } },
        };
        cmd_buffer.blitImage(image.image, vk::ImageLayout::eTransferSrcOptimal, info->texture.image, vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
    }

    info->texture.transition_to(cmd_buffer, vkutil::ImageLayout::DepthStencilReadOnly, vkutil::ds_subresource_range);
    const vk::MemoryBarrier copied{
        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, copied, {}, {});
}

void VKSurfaceCache::destroy_associated_framebuffers(const VKRenderTarget *render_target) {
    if (!render_target)
        return;

    destroy_framebuffers(render_target->color.view);
    destroy_framebuffers(render_target->depthstencil.view);
}

vk::ImageView VKSurfaceCache::sourcing_color_surface_for_presentation(MemState &mem, Ptr<const void> address, uint32_t pitch, Viewport &viewport) {
    // get closest surface with an address below address
    auto ite = color_address_lookup.upper_bound({ &mem, address.address() });
    if (ite == color_address_lookup.begin() || std::prev(ite)->first.address_space != &mem) {
        return nullptr;
    }
    --ite;

    ColorSurfaceCacheInfo &info = *ite->second;
    if (info.data.address() + info.total_bytes <= address.address()) {
        // they do not overlap
        LOG_DEBUG("Cached Vulkan surface {:#x} does not cover framebuffer {:#x}", info.data.address(), address.address());
        return nullptr;
    }

    if (info.stride_bytes != pitch * 4) {
        LOG_DEBUG("Vulkan presentation stride mismatch: framebuffer {:#x} pitch {}, surface {:#x} stride {} bytes",
            address.address(), pitch, info.data.address(), info.stride_bytes);
        return nullptr;
    }

    if (info.tiling == SurfaceTiling::Tiled) {
    }

    // In assumption the format is RGBA8
    const size_t data_delta = address.address() - ite->first.address;
    uint32_t limited_height = viewport.height;
    if ((data_delta % (pitch * 4)) == 0) {
        uint32_t start_sourced_line = static_cast<uint32_t>((data_delta / (pitch * 4)) * state.res_multiplier);
        if ((start_sourced_line + viewport.height) > info.height) {
            // Sometimes the surface is just missing a little bit of lines
            if (start_sourced_line < info.height) {
                // Just limit the height and display it
                limited_height = info.height - start_sourced_line;
            } else {
                LOG_ERROR("Trying to present non-existent segment in cached color surface!");
                return nullptr;
            }
        }

        // Compute position in texture
        viewport.offset_x = 0;
        viewport.offset_y = start_sourced_line;
        viewport.width = std::min(viewport.width, static_cast<uint32_t>(info.width));
        viewport.height = limited_height;
        viewport.texture_width = info.width;
        viewport.texture_height = info.height;

        if (info.swizzle == vkutil::rgba_mapping && info.texture.format == vk::Format::eR8G8B8A8Unorm)
            return info.texture.view;

        // the right swizzle and without gamma correction
        return retrieve_alternate_view(info, vk::Format::eR8G8B8A8Unorm, vkutil::color_to_texture_swizzle(info.swizzle, vkutil::rgba_mapping), 1, false);
    }

    return nullptr;
}

std::vector<uint32_t> VKSurfaceCache::dump_frame(MemState &mem, Ptr<const void> address, uint32_t width, uint32_t height, uint32_t pitch) {
    // get closest surface with an address below address
    auto ite = color_address_lookup.upper_bound({ &mem, address.address() });
    if (ite == color_address_lookup.begin() || std::prev(ite)->first.address_space != &mem) {
        return {};
    }
    --ite;

    const ColorSurfaceCacheInfo &info = *ite->second;

    const uint32_t data_delta = address.address() - ite->first.address;
    const uint32_t pitch_byte = pitch * 4;
    if (info.stride_bytes != pitch_byte || data_delta % pitch_byte != 0)
        return {};

    const uint32_t line_delta = static_cast<uint32_t>((data_delta / pitch_byte) * state.res_multiplier);
    if (line_delta >= info.height)
        return {};

    const uint32_t real_height = std::min(height, info.height - line_delta);
    // the frame can be wider than the surface, only copy what the surface has
    const uint32_t copy_width = std::min(width, static_cast<uint32_t>(info.width));

    // a stretched frame can be huge once multiplied by the resolution, don't take a screenshot of it
    constexpr size_t MAX_DUMP_BYTES = 1ull << 30;
    const size_t pixel_count = static_cast<size_t>(width) * height;
    const size_t byte_count = pixel_count * 4;
    if (byte_count > MAX_DUMP_BYTES)
        return {};

    std::vector<uint32_t> frame(pixel_count, 0);

    // we need a temporary buffer and command buffer for this
    // this is a raii buffer, it will be destroyed at the end of this function
    vkutil::Buffer temp_buff(byte_count);
    temp_buff.init_buffer(vk::BufferUsageFlagBits::eTransferDst, vkutil::vma_mapped_alloc);
    if (!temp_buff.mapped_data)
        return {};
    // the parts the copy doesn't write must not be left uninitialized
    memset(temp_buff.mapped_data, 0, byte_count);

    // Capture runs outside the render thread, so it must not record into its command pool.
    const vk::CommandPoolCreateInfo pool_info{
        .flags = vk::CommandPoolCreateFlagBits::eTransient,
        .queueFamilyIndex = state.general_family_index
    };
    const auto command_pool = state.device.createCommandPoolUnique(pool_info);
    vk::CommandBuffer cmd_buffer = vkutil::create_single_time_command(state.device, *command_pool);

    // layout is general, we can directly copy from it
    vk::BufferImageCopy image_copy{
        .bufferOffset = 0,
        .bufferRowLength = width,
        .bufferImageHeight = height,
        .imageSubresource = vkutil::color_subresource_layer,
        .imageOffset = { 0, static_cast<int>(line_delta), 0 },
        .imageExtent = { copy_width, real_height, 1 }
    };
    cmd_buffer.copyImageToBuffer(info.texture.image, vk::ImageLayout::eGeneral, temp_buff.buffer, image_copy);

    // this will cause a waitIdle, not an issue
    {
        std::lock_guard<std::mutex> lock(state.queue_mutex);
        vkutil::end_single_time_command(state.device, state.general_queue, *command_pool, cmd_buffer);
    }

    memcpy(frame.data(), temp_buff.mapped_data, byte_count);

    return frame;
}

} // namespace renderer::vulkan
