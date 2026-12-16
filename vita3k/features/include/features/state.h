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

#pragma once

struct FeatureState {
    bool support_shader_interlock = false; ///< First option for blending. Using this with ordered execution mode.
    bool support_texture_barrier = false; ///< Second option for blending. Slower but work on 3 vendors.
    bool direct_fragcolor = false;
    bool spirv_shader = false;
    bool support_get_texture_sub_image = false;
    bool preserve_f16_nan_as_u16 = false; ///< Emit store of 4xU16 to draw buffer 1. This buffer is expected to be U16U16U16U16, which can be casted to F16F16F16F16. This is to preserve some drivers's behaviour of casting NaN to default value when store in framebuffer, not keeping its original value.
    bool support_unknown_format = false;
    bool support_rgb_attributes = true; ///< Do the GPU supports RGB (3 components) vertex attribute? If not (AMD GPU), some modifications must be applied to the renderer and the shader recompiler
    bool use_mask_bit = false; ///< Emulate the GXM mask bit used to reject fragments independently of depth/stencil.
    bool enable_memory_mapping = false; ///< Is the host GPU memory directly mapped with gxm memory?
    bool support_scaled_attribute_formats = true; // can we pass integer to the shader and read them as floats? This is not supported on some Android GPUs
    bool use_texture_viewport = false; ///< Are we using texture viewports in the shader
    bool use_f16_conversion = false; ///< Convert halves with OpFConvert. Vulkan: the AMD compiler crashes on some packHalf2x16/unpackHalf2x16 chains. OpenGL: packHalf2x16 truncates on AMD
    bool emulate_vita_precision = false; ///< High accuracy: the shaders compute like a Vita where it costs: the exact packing of halves, the interpolated values kept to its precision, the 2D textures sampled at its coordinates and the 8-bit ones filtered with its precision
    bool f16_float_controls = false; ///< Vulkan: the shaders state that halves round to nearest even and keep their subnormals (float controls), as a Vita does, so OpFConvert packs them exactly on any GPU
    bool discard_disabled_side = true; ///< OpenGL only: discard the fragments of a side whose fragment program is disabled
    bool support_zero_to_one_depth = false; ///< Is the OpenGL clip space depth [0,1] like GXM (glClipControl)?
    bool support_geometry_point_size = false; ///< Vulkan: a geometry shader can pass on the size of a point, and points can be larger than a pixel
    bool support_vita_iterators = false; ///< A geometry shader can give the fragment shader the corners of a triangle, with as many inputs as that takes
    bool emulate_vita_depth = false; ///< High accuracy: the fragment shader computes the depth of the pixels of a triangle as the Vita does, with 64-bit integers, and writes it, after a geometry shader. A shader that writes it cannot have its depth test before it runs, as one that reads the surface with shader interlock has.

    bool is_programmable_blending_supported() const {
        return support_shader_interlock || support_texture_barrier || direct_fragcolor;
    }

    bool is_programmable_blending_need_to_bind_color_attachment() const {
        return (support_texture_barrier || support_shader_interlock) && !direct_fragcolor;
    }

    bool should_use_shader_interlock() const {
        return support_shader_interlock && !direct_fragcolor;
    }

    bool should_use_texture_barrier() const {
        return support_texture_barrier && !support_shader_interlock && !direct_fragcolor;
    }
};
