/**
 * @file render_opengl.h
 * @copyright 2003-2025 projectM Team
 * @brief Functions to configure and render projectM visuals using OpenGL.
 *
 * projectM -- Milkdrop-esque visualisation SDK
 * Copyright (C)2003-2024 projectM Team
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 * See 'LICENSE.txt' included within this release
 *
 */

#pragma once

#include "projectM-4/types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Renders a single frame.
 *
 * The frame is drawn to the default framebuffer. See projectm_opengl_render_frame_fbo() for how
 * the color depth of the framebuffer is used.
 *
 * @param instance The projectM instance handle.
 * @since 4.0.0
 */
PROJECTM_EXPORT void projectm_opengl_render_frame(projectm_handle instance);

/**
 * @brief Renders a single frame into a user-defined framebuffer object.
 *
 * projectM renders presets into internal images before drawing the result to the framebuffer.
 * These images have 8 bits per color channel. If the first color buffer of the framebuffer has
 * more than 8 bits per channel, e.g. GL_RGB10_A2 or GL_RGBA16F, they are created with 10 bits per
 * channel (GL_RGB10_A2) instead, which gives smoother gradients. The color depth is checked in
 * every frame; if it changes, the images are created again and the current image is lost.
 *
 * @param instance The projectM instance handle.
 * @param framebuffer_object_id The OpenGL FBO ID to render to.
 * @since 4.2.0
 */
PROJECTM_EXPORT void projectm_opengl_render_frame_fbo(projectm_handle instance, uint32_t framebuffer_object_id);

#define PROJECTM_HAS_DIRECT_OUTPUT 1
/** Render once. Negative y disables direct output. When direct is false,
 * use the returned borrowed texture or the fallback FBO if zero. */
PROJECTM_EXPORT uint32_t projectm_render_trial(projectm_handle instance, uint32_t fallback,
    uint32_t destination, int y, int width, int height, int* direct, double* mesh_ms, int* adaptable);

#define PROJECTM_HAS_RESIZE_FEEDBACK 1
#define PROJECTM_HAS_NEON_MESH 1
#define PROJECTM_HAS_CLASSIC_DIRECT 1
#define PROJECTM_HAS_MESH_MATH 1
#define PROJECTM_HAS_MESH_INVARIANTS 1
#define PROJECTM_HAS_MESH_ARITHMETIC 1
#define PROJECTM_HAS_TILE_DISCARD 1
#define PROJECTM_HAS_FOLDED_FLIPS 1
PROJECTM_EXPORT uint32_t projectm_flip_draws(projectm_handle instance);

#define PROJECTM_HAS_FEEDBACK_OPTIONS 1
/** Set before loading presets. Bits: 1 cache flip, 2 omit unused vector map,
 * 4 retain static mesh data, 8 fold Y flips into sampling, 16 discard overwritten tiles,
 * 32 accelerate per-vertex arithmetic, 64 reuse frame-invariant operations with 32,
 * 128 extend arithmetic with pure math and selection,
 * 256 allow direct classic composites with native orientation (8),
 * 512 pair independent FP64 vertices on AArch64 with bit 32. Zero preserves the original pipeline. */
PROJECTM_EXPORT void projectm_set_feedback_options(projectm_handle instance, uint32_t options);

#define PROJECTM_HAS_BORROWED_OUTPUT 1
/** Render once. A nonzero result is a borrowed GL_TEXTURE_2D for immediate
 * sampling before the next projectM call. Never delete it. Zero selects the
 * ordinary FBO path (including transitions and sprites). */
PROJECTM_EXPORT uint32_t projectm_opengl_render_frame_borrow(projectm_handle instance, uint32_t fallback_fbo);

/**
 * @brief Burn-in the provided texture into the active preset(s) main texture.
 *
 * During transitions, the image is drawn onto both active presets.
 *
 * @param instance The projectM instance handle.
 * @param texture The OpenGL texture ID to draw onto the current preset.
 * @param left The left offset in screen coordinates.
 * @param top The top offset in screen coordinates.
 * @param width The width in screen coordinates. Negative values will flip the image horizontally.
 * @param height The height in screen coordinates. Negative values will flip the image vertically.
 * @since 4.2.0
 */
PROJECTM_EXPORT void projectm_opengl_burn_texture(projectm_handle instance, uint32_t texture, int left, int top, int width, int height);

#ifdef __cplusplus
} // extern "C"
#endif
