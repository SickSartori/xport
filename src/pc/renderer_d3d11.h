#pragma once

// Direct3D 11 back end for the emulated NV2A. Called only from the GPU thread.

#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "pc/nv2a_combiner.h"
#include "pc/nv2a_texture.h"

namespace xport::pc {

// A vertex after the NV2A vertex program. The position is in pixels of the target surface, times w (x * w,
// y * w, z * w, w); the renderer maps it to clip space with the surface's real size.
struct RenderVertex {
    float position[4];
    float diffuse[4];
    float specular[4];
    float texture[4][4];
    float fog;
};

struct SurfaceState {
    uint32_t color_address;  // physical
    uint32_t zeta_address;   // physical, 0 if none
    uint32_t width;          // the whole surface: what pixel coordinates are relative to
    uint32_t height;
    uint32_t clip_x, clip_y, clip_width, clip_height;  // where draws may write (NV097_SET_SURFACE_CLIP_*)
    // Anti-aliasing: real pixels per coordinate the game gives (positions), across and down.
    uint32_t pixels_x = 1, pixels_y = 1;
};

// Before anything of DXGI or Direct3D 11. Asked once and remembered: without Vulkan, DXVK (Proton) says no the first time and crashes
// at the next, D3D11CreateDevice included.
bool dxgi_starts();

struct TextureStage {
    bool enabled;
    TextureDescriptor descriptor;
    uint32_t address_mode;  // NV097_SET_TEXTURE_ADDRESS
    uint32_t filter;        // NV097_SET_TEXTURE_FILTER
};

struct DrawState {
    CombinerProgram program;
    CombinerConstants constants;
    TextureStage textures[4];
    bool blend_enable;
    uint32_t blend_source, blend_destination, blend_equation;
    float blend_color[4];
    bool depth_test;
    uint32_t depth_function;  // 0x200 + compare
    bool depth_write;
    uint32_t color_mask;  // NV097_SET_COLOR_MASK
    // NV097_SET_STENCIL_*: OpenGL compare functions (0x200 + n) and operations (KEEP 0x1E00, REPLACE 0x1E01...).
    bool stencil_test;
    uint32_t stencil_function, stencil_reference, stencil_read_mask, stencil_write_mask;
    uint32_t stencil_fail, stencil_depth_fail, stencil_pass;
    // NV097_SET_CULL_FACE_ENABLE / SET_CULL_FACE (FRONT 0x404, BACK 0x405, FRONT_AND_BACK 0x408) / SET_FRONT_FACE
    // (CW 0x900, CCW 0x901). The game relies on it for light volumes (headlights): without it the volume's front
    // and back faces both count and the light fills a solid white ellipse.
    bool cull_enable;
    uint32_t cull_face, front_face;
    // NV097_SET_POLYGON_OFFSET_FILL_ENABLE / _SCALE_FACTOR / _BIAS: decals drawn over coplanar surfaces rely on it.
    bool offset_fill = false;
    float offset_scale = 0, offset_bias = 0;
    // A flat draw's extent on the surface in pixels, worked out on the CPU (left > right when not): sharp_2d enlarges
    // the textures of such draws, and a game may narrow them (renderer_game_narrowing: MC3's HUD in 16:9).
    float screen_left, screen_right, screen_top, screen_bottom;
    // For the game only, worked out on the CPU with the draw and read on the thread that draws it (a global written on
    // the CPU's thread was another draw's by then, with the render thread): a small draw that is not flat, its extent in
    // pixels (left > right when none; Spider-Man 2's tilted minimap), and whether its positions are in screen space.
    float extent_left = 1, extent_right = 0, extent_top = 0, extent_bottom = 0;
    bool screen_space = false;
};

// Fixed-function vertex transform done on the GPU: the state the CPU version (nv2a_kelvin.cpp) reads, laid out as
// float4 rows for the shader's constant buffer. Matrices are rows dotted with the input vector.
struct alignas(16) FixedFunctionConstants {
    float composite[4][4];
    float model_view[4][4];
    float inverse_model_view[4][4];
    float texture_matrix[4][4][4];      // per stage
    float texgen_plane[4][4][4];        // per stage, S T R Q
    int32_t texgen_mode[4][4];          // per stage, S T R Q: 0 none, 1 eye linear, 2 object linear
    float attribute_default[16][4];     // attributes without an array
    // x: byte offset of vertex 0's attribute inside the vertex data (may be negative: only the indices used are
    // uploaded), y: stride, z: NV097_SET_VERTEX_DATA_ARRAY_FORMAT type | size << 4, w: 1 = from the data, 0 = default
    int32_t attribute_layout[16][4];
    float light[8][32];                 // NV097_SET_LIGHT_* blocks
    float viewport_offset[4];
    float eye_position[4];
    float scene_ambient[4];
    float material_emission[4];         // w: material alpha
    float specular_params[8];
    float fog_plane[4];
    float fog_params[4];
    uint32_t flags;                     // kFixedFunction* below
    uint32_t color_material, light_enable_mask, fog_gen_mode;
    uint32_t fog_mode, texture_matrix_mask, padding;
    float clip_max;
};
constexpr uint32_t kFixedFunctionLighting = 1, kFixedFunctionSpecular = 2, kFixedFunctionFog = 4,
                   kFixedFunctionNormalize = 8, kFixedFunctionSeparateSpecular = 16, kFixedFunctionLocalEye = 32;

bool renderer_start(HWND window);
// Debugging: the BGRA pixel at (x, y) of the render target at `address` (reads back from the GPU: slow).
// Returns false when there is no such target.
bool renderer_probe(uint32_t address, uint32_t x, uint32_t y, uint8_t bgra[4]);
// Debugging: saves the render target at `address` as <prefix>-<frame>.bmp (colour and alpha side by side).
void renderer_dump_target(uint32_t address, const char* prefix);
// Time spent producing vertices (vertex program / fixed function), for the statistics logged every 10 s.
void renderer_note_vertex_work(uint64_t ticks, uint32_t vertices);
// Running totals of the renderer's work, never reset (a frame's share is a difference): on the GPU thread making
// vertices and handing draws over (queued, or drawn there), and draws; hashing, decoding and uploading textures (ms),
// on the render thread when it is on.
struct RendererThreadTimes {
    double vertices_ms = 0, hash_ms = 0, upload_ms = 0, handing_ms = 0;
    uint64_t draws = 0;
};
RendererThreadTimes renderer_thread_times();
void renderer_clear(const SurfaceState& surface, uint32_t flags, uint32_t color, uint32_t depth_stencil, int x0, int y0,
                    int x1, int y1);
void renderer_draw(const SurfaceState& surface, const DrawState& state, const std::vector<RenderVertex>& triangles);
// Whether a draw on `surface` comes after the 3D scene on a frame that is shown (where the HUD is drawn).
bool renderer_over_shown_scene(const SurfaceState& surface);

// Draws and clears are done by a render thread, in the order they were asked for (renderer_d3d11.cpp, "the render
// thread"); setting render_thread 0 keeps them on the calling thread. For whoever feeds the renderer:
// - renderer_progress(value): how far the game's commands have been read; the next draw or clear asked for carries it,
//   and when the render thread has done that one it calls the function given to renderer_set_progress with it.
// - renderer_idle(): nothing is waiting to be drawn (the caller may then publish its progress itself).
// - renderer_mark(): queues nothing but the progress.
// - renderer_flush(): waits until everything asked for is drawn. The other functions of this file do it themselves.
// - renderer_after_drawing(call, first, second): calls it when everything asked for so far is drawn, without waiting:
//   at once if nothing is waiting, else from the render thread in its turn (a fence the game reads from memory).
void renderer_set_progress(void (*publish)(uint32_t));
void renderer_progress(uint32_t value);
bool renderer_idle();
void renderer_mark();
void renderer_flush();
void renderer_after_drawing(void (*call)(uint32_t, uint32_t), uint32_t first, uint32_t second);
// Whether renderer_draw_fixed_function is available (shader compiled, buffers usable).
bool renderer_has_fixed_function();
// One more folder of replacement pictures, read after textures_replace (its pictures win): beside the exe (a set the
// port ships), then in the data folder (the player's own, over those).
// For a set the player picks in the settings (mc3port's redrawn original HUD); "" for none. Called again while the
// game runs, it applies at the next Present, with every texture made again.
void renderer_replacement_folder(const char* name);
// A PNG or JPEG as BGRA, on any thread (the launcher's logo too).
bool renderer_load_picture(const std::filesystem::path& file, std::vector<uint8_t>& bgra, UINT& width, UINT& height);
// The same draw with the fixed-function transform on the GPU: `vertex_data` holds the guest vertex bytes (4-byte
// multiple) the shader decodes through constants.attribute_layout, `indices` the triangle list of vertex numbers.
// `transform_generation`: a number the caller changes whenever the big blocks of the constants change (matrices, texgen,
// lights; a vertex program's constant memory); 0 = not known. With the same number as the last draw of its kind, only the
// small per-draw parts of the constants are queued (the attributes' layout and defaults, fog and the like).
void renderer_draw_fixed_function(const SurfaceState& surface, const DrawState& state,
                                  const FixedFunctionConstants& constants, const void* vertex_data,
                                  uint32_t vertex_bytes, const std::vector<uint32_t>& indices,
                                  uint32_t transform_generation = 0);
// The vertex bytes in pieces of guest memory, `total` long (4-byte multiple; zeros after the pieces): queued without
// first being gathered into one buffer.
struct VertexPieces {
    const uint8_t* bytes[16];
    uint32_t sizes[16];
    uint32_t count = 0, total = 0;
};
void renderer_draw_fixed_function(const SurfaceState& surface, const DrawState& state,
                                  const FixedFunctionConstants& constants, const VertexPieces& vertices,
                                  const std::vector<uint32_t>& indices, uint32_t transform_generation = 0);
// A vertex program on the GPU: its constant memory, and the attributes as for the fixed function.
struct alignas(16) ProgramConstants {
    float constants[192][4];
    float attribute_default[16][4];
    int32_t attribute_layout[16][4];  // as FixedFunctionConstants::attribute_layout
    float fog_params[4];
    uint32_t fog_enabled, fog_mode, padding;
    float clip_max;
};
// Makes the vertex program `key` ready on the GPU, compiling `source()` (VertexProgram::hlsl) the first time.
// False when it cannot run there (it did not compile): the CPU then runs it.
bool renderer_prepare_program(uint64_t key, const std::function<std::string()>& source);
// A draw whose vertices go through the prepared vertex program `key`; the rest as renderer_draw_fixed_function.
void renderer_draw_program(const SurfaceState& surface, const DrawState& state, uint64_t key,
                           const ProgramConstants& constants, const void* vertex_data, uint32_t vertex_bytes,
                           const std::vector<uint32_t>& indices, uint32_t transform_generation = 0);
void renderer_draw_program(const SurfaceState& surface, const DrawState& state, uint64_t key,
                           const ProgramConstants& constants, const VertexPieces& vertices,
                           const std::vector<uint32_t>& indices, uint32_t transform_generation = 0);
// A rectangle copy between two surfaces (NV09F image blit, SRCCOPY). Addresses are physical.
struct BlitRequest {
    uint32_t source, destination;
    uint32_t source_pitch, destination_pitch, bytes_per_pixel;
    uint32_t source_x, source_y, destination_x, destination_y;
    uint32_t width, height;
};
// Between render targets the copy stays on the GPU; otherwise guest memory is copied (and uploaded into the
// destination render target, if there is one).
void renderer_blit(const BlitRequest& blit);

// Shows the surface at `address`; falls back to the guest memory there when nothing was rendered to it.
void renderer_present(uint32_t address, uint32_t width, uint32_t height, uint32_t pitch);

// The shape the picture is shown in, by setting widescreen: 0 = 4:3; 1 = 16:9 (the game then draws for a widescreen
// TV); 2 = the screen's own shape when it is wider (21:9, 32:9; the port then gives the game that shape), else 16:9.
// Frames with no 3D scene (films, loading screens) are shown at 16:9 at most.
float renderer_aspect();
// Wider than 16:9 only: a draw with a vertex in perspective (w not 1) went into the frame being drawn on the surface at
// `address` (the game's GPU front end tells, from the first vertex of its draws until one is). Per surface: the game
// draws the next frame while the last one waits to be shown.
void renderer_note_scene(uint32_t address);
bool renderer_scene_noted(uint32_t address);
// Where the last frame shown is in the window (for the new HUD, drawn over it).
// Where the last frame shown is in the window, without the overscan edges (MC3's new HUD is drawn over it).
struct ShownPicture {
    float surface_left, surface_top, surface_width, surface_height;
    float window_left, window_top, window_width, window_height;
    uint32_t width = 0, height = 0;  // the whole frame, in coordinates
};
ShownPicture renderer_shown_picture();
// Blurs the render target at `address` in place, colour and alpha, over about `radius` of the game's pixels each way.
// On the render thread, before a draw's state is bound: from renderer_game_narrowing. `width` x `height`: the picture
// the game reads in it (a linear texture's rectangle), when smaller than the target; 0 = all of it.
void renderer_soften_target(uint32_t address, float radius, uint32_t width = 0, uint32_t height = 0);
// The same for a buffer of light, guided by the depth buffer at `depth_address` it was tested against, of the same size:
// blurred along each surface, never across an outline. False, and nothing done, without that depth buffer.
bool renderer_soften_light(uint32_t address, uint32_t depth_address, float radius, uint32_t width = 0, uint32_t height = 0);
// Whether a frame at this address has been shown (the frame buffers).
bool renderer_surface_shown(uint32_t address);
// The surface a draw last read while drawing into it (MC3's motion blur buffer), 0 if none yet.
uint32_t renderer_self_read_surface();
// The hash that names replacement and dumped textures (textures_replace).
uint64_t renderer_texture_hash(const uint8_t* data, size_t size);

// --- The game's part of the renderer: each game's renderer_game.cpp defines these, empty where it adds nothing. ---

// A narrowed draw once more, moved across by so many pixels of the game's as shown, inside a rectangle as shown.
struct RendererCopy {
    float across = 0, left = 0, top = 0, right = 0, bottom = 0;
};
// A flat draw (or a clear) narrowed across towards a column, before the coordinates become pixels.
struct RendererNarrowing {
    float factor = 1, anchor = 0;
    float factor_y = 1, anchor_y = 0;  // the same down (Spider-Man 2's smaller minimap)
    const RendererCopy* copies = nullptr;  // drawn right after it (MC3's loading screens); only with a factor other than 1
    int copy_count = 0;
    float apply(float x) const { return anchor + (x - anchor) * factor; }
    float apply_y(float y) const { return anchor_y + (y - anchor_y) * factor_y; }
};
// For each draw: its extent on the surface is state.screen_* (left > right when it is not flat).
RendererNarrowing renderer_game_narrowing(const SurfaceState& surface, const DrawState& state);
// For each clear of some channels (`channels`: NV097_CLEAR_SURFACE bits 4-7), the rectangle may grow.
void renderer_game_clear(const SurfaceState& surface, uint32_t channels, int& x0, int& y0, int& x1, int& y1);
// A texture to enlarge with sharp_2d although it is not on a flat draw.
bool renderer_game_enlarge(const TextureDescriptor& texture);
// A decoded texture's top level, which the game may draw over; true if it did (its lower levels are then left out).
bool renderer_game_texture(const TextureDescriptor& texture, const uint8_t* memory, uint32_t bytes, TextureImage& image);
// For each draw: alpha_reference[1] and [2] fade the draw's colour and alpha (0 = as drawn).
void renderer_game_draw(const SurfaceState& surface, const DrawState& state, float alpha_reference[4]);
// Each frame shown, under the lock of the final picture.
void renderer_game_frame_shown();

// F10: the modern effects (mc3port.ini) off and on, to compare with the original picture.
void renderer_toggle_effects();
void renderer_set_effects(bool on);

// Drawn over every presented frame (the in-game menu, the frame counter), on the GPU thread, into the window's back
// buffer of `width` x `height` pixels. nullptr removes it.
using RendererOverlay = void (*)(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11RenderTargetView* target,
                                 uint32_t width, uint32_t height);
void renderer_set_overlay(RendererOverlay overlay);

}  // namespace xport::pc
