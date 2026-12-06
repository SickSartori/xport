#include "pc/texture_upscale.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace xport::pc {
namespace {

// Colour premultiplied by its alpha, 0 to 1: interpolating it puts no fringe around transparent parts. Not for the
// scene's textures (`straight`): there alpha is often something else (how much a road shines, a wall's light), and
// where it was 0 the colour was lost: black blotches on roads and walls.
struct Pixel {
    float r = 0, g = 0, b = 0, a = 0;
};
Pixel operator+(Pixel x, Pixel y) { return {x.r + y.r, x.g + y.g, x.b + y.b, x.a + y.a}; }
Pixel operator-(Pixel x, Pixel y) { return {x.r - y.r, x.g - y.g, x.b - y.b, x.a - y.a}; }
Pixel operator*(Pixel x, float k) { return {x.r * k, x.g * k, x.b * k, x.a * k}; }

// |v| by clearing the sign bit: the same value as std::fabs, without a call to the library for each (the enlarging
// made over a hundred million of them a second).
float absolute(float v) {
    uint32_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    bits &= 0x7FFFFFFFu;
    std::memcpy(&v, &bits, sizeof bits);
    return v;
}

float difference(Pixel x, Pixel y) {
    return absolute(x.r - y.r) + absolute(x.g - y.g) + absolute(x.b - y.b) + absolute(x.a - y.a);
}

struct Image {
    int width = 0, height = 0;
    // A texture of the scene: outside an edge comes the opposite one (they repeat), else the edge itself; and its
    // colour is not premultiplied (from_bgra).
    bool tiled = false;
    std::vector<Pixel> pixels;
    Pixel& at(int x, int y) { return pixels[static_cast<size_t>(y) * width + x]; }
    Pixel get(int x, int y) const {
        if (tiled) {
            x = ((x % width) + width) % width, y = ((y % height) + height) % height;
        } else {
            x = std::clamp(x, 0, width - 1), y = std::clamp(y, 0, height - 1);
        }
        return pixels[static_cast<size_t>(y) * width + x];
    }
};

Pixel from_bgra(const uint8_t* p, bool straight) {
    const float a = p[3] / 255.0f;
    if (straight) return {p[2] / 255.0f, p[1] / 255.0f, p[0] / 255.0f, a};
    return {p[2] / 255.0f * a, p[1] / 255.0f * a, p[0] / 255.0f * a, a};
}

// --- BC1 to BC3 (DXT1 to DXT5): 4x4 blocks of two 5:6:5 colours and 2-bit indices, BC2 and BC3 with alpha first.

void colour_block(const uint8_t* block, bool always_four, uint8_t out[16][4]) {
    const uint32_t c0 = block[0] | block[1] << 8, c1 = block[2] | block[3] << 8;
    const auto expand = [](uint32_t c, uint8_t* bgra) {
        const uint32_t r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
        bgra[0] = static_cast<uint8_t>(b << 3 | b >> 2);
        bgra[1] = static_cast<uint8_t>(g << 2 | g >> 4);
        bgra[2] = static_cast<uint8_t>(r << 3 | r >> 2);
        bgra[3] = 255;
    };
    uint8_t palette[4][4];
    expand(c0, palette[0]);
    expand(c1, palette[1]);
    for (int k = 0; k < 3; ++k) {
        if (always_four || c0 > c1) {
            palette[2][k] = static_cast<uint8_t>((2 * palette[0][k] + palette[1][k] + 1) / 3);
            palette[3][k] = static_cast<uint8_t>((palette[0][k] + 2 * palette[1][k] + 1) / 3);
        } else {
            palette[2][k] = static_cast<uint8_t>((palette[0][k] + palette[1][k]) / 2);
            palette[3][k] = 0;
        }
    }
    palette[2][3] = 255;
    palette[3][3] = (always_four || c0 > c1) ? 255 : 0;
    const uint32_t indices = block[4] | block[5] << 8 | block[6] << 16 | static_cast<uint32_t>(block[7]) << 24;
    for (int i = 0; i < 16; ++i) {
        const uint8_t* c = palette[indices >> (2 * i) & 3];
        std::copy(c, c + 4, out[i]);
    }
}

Image decode_bc(const TextureImage& image, bool straight) {
    Image out;
    out.width = static_cast<int>(image.width), out.height = static_cast<int>(image.height);
    out.pixels.resize(static_cast<size_t>(out.width) * out.height);
    const int block_bytes = image.layout == TextureLayout::Bc1 ? 8 : 16;
    for (int by = 0; by < (out.height + 3) / 4; ++by) {
        for (int bx = 0; bx < (out.width + 3) / 4; ++bx) {
            const uint8_t* block = image.data.data() + static_cast<size_t>(by) * image.row_pitch + bx * block_bytes;
            uint8_t texels[16][4];
            if (image.layout == TextureLayout::Bc1) {
                colour_block(block, false, texels);
            } else {
                colour_block(block + 8, true, texels);
                if (image.layout == TextureLayout::Bc2) {
                    for (int i = 0; i < 16; ++i) texels[i][3] = static_cast<uint8_t>((block[i / 2] >> (4 * (i & 1)) & 15) * 17);
                } else {
                    const uint32_t a0 = block[0], a1 = block[1];
                    uint32_t alphas[8] = {a0, a1};
                    for (uint32_t k = 2; k < 8; ++k) {
                        alphas[k] = a0 > a1 ? ((8 - k) * a0 + (k - 1) * a1) / 7
                                    : k < 6 ? ((6 - k) * a0 + (k - 1) * a1) / 5
                                    : k == 6 ? 0u
                                             : 255u;
                    }
                    uint64_t bits = 0;
                    for (int k = 0; k < 6; ++k) bits |= static_cast<uint64_t>(block[2 + k]) << (8 * k);
                    for (int i = 0; i < 16; ++i) texels[i][3] = static_cast<uint8_t>(alphas[bits >> (3 * i) & 7]);
                }
            }
            for (int i = 0; i < 16; ++i) {
                const int x = bx * 4 + i % 4, y = by * 4 + i / 4;
                if (x < out.width && y < out.height) out.at(x, y) = from_bgra(texels[i], straight);
            }
        }
    }
    return out;
}

// The compression's 4x4 blocks show as steps across their borders: small steps there are softened, the real
// edges (a large step) stay.
void soften_block_borders(Image& image) {
    constexpr float kStep = 0.08f;
    const auto soften = [&](Pixel& p, Pixel& q) {
        const Pixel d = q - p;
        if (std::max(std::max(absolute(d.r), absolute(d.g)), std::max(absolute(d.b), absolute(d.a))) >= kStep) return;
        p = p + d * 0.25f;
        q = q - d * 0.25f;
    };
    for (int y = 0; y < image.height; ++y) {
        for (int x = 3; x + 1 < image.width; x += 4) soften(image.at(x, y), image.at(x + 1, y));
    }
    for (int y = 3; y + 1 < image.height; y += 4) {
        for (int x = 0; x < image.width; ++x) soften(image.at(x, y), image.at(x, y + 1));
    }
}

Pixel cubic(Pixel a, Pixel b, Pixel c, Pixel d) { return (b + c) * (9.0f / 16) - (a + d) * (1.0f / 16); }

// Between two interpolations across the two directions, the one along the edge (where the picture changes less):
// one when the difference is clear, else a blend that leans on it. Then kept within the neighbours, so that no
// ring of overshoot forms around an edge (directional cubic convolution, Zhou, Shen and Huang, 2012).
Pixel choose(Pixel along_a, float change_along_a, Pixel along_b, float change_along_b, Pixel n0, Pixel n1, Pixel n2,
             Pixel n3) {
    Pixel v;
    if (1 + change_along_b > 1.15f * (1 + change_along_a)) {
        v = along_a;
    } else if (1 + change_along_a > 1.15f * (1 + change_along_b)) {
        v = along_b;
    } else {
        const float wa = 1 / (1 + std::pow(change_along_a, 5.0f)), wb = 1 / (1 + std::pow(change_along_b, 5.0f));
        v = (along_a * wa + along_b * wb) * (1 / (wa + wb));
    }
    const auto keep = [](float value, float a, float b, float c, float d) {
        return std::clamp(value, std::min(std::min(a, b), std::min(c, d)), std::max(std::max(a, b), std::max(c, d)));
    };
    return {keep(v.r, n0.r, n1.r, n2.r, n3.r), keep(v.g, n0.g, n1.g, n2.g, n3.g), keep(v.b, n0.b, n1.b, n2.b, n3.b),
            keep(v.a, n0.a, n1.a, n2.a, n3.a)};
}

// A plane with a border of kPad around it, so that the neighbours of a texel at the edge are read without a test.
constexpr int kPad = 3;
template <typename T>
struct Plane {
    int w = 0, h = 0, stride = 0;
    std::vector<T> v;
    void make(int width, int height) {
        w = width, h = height, stride = width + 2 * kPad;
        v.assign(static_cast<size_t>(stride) * (height + 2 * kPad), T());
    }
    T& operator()(int x, int y) { return v[static_cast<size_t>(y + kPad) * stride + x + kPad]; }
    const T& operator()(int x, int y) const { return v[static_cast<size_t>(y + kPad) * stride + x + kPad]; }
};

// The differences between neighbours of `plane`, each once (the sums below read them over and over): across (x, y)
// to (x + 1, y), down (x, y) to (x, y + 1), and along the two diagonals from (x, y) and from (x + 1, y).
struct Differences {
    Plane<float> across, down, back, forward;
};
Differences differences(const Plane<Pixel>& p, bool diagonals) {
    Differences d;
    d.across.make(p.w, p.h), d.down.make(p.w, p.h);
    if (diagonals) d.back.make(p.w, p.h), d.forward.make(p.w, p.h);
    for (int y = -kPad; y < p.h + kPad - 1; ++y) {
        for (int x = -kPad; x < p.w + kPad - 1; ++x) {
            d.across(x, y) = difference(p(x, y), p(x + 1, y));
            d.down(x, y) = difference(p(x, y), p(x, y + 1));
            if (diagonals) {
                d.back(x, y) = difference(p(x, y), p(x + 1, y + 1));
                d.forward(x, y) = difference(p(x + 1, y), p(x, y + 1));
            }
        }
    }
    return d;
}

Image twice(const Image& in) {
    const int w = in.width, h = in.height;
    Image out;
    out.width = w * 2, out.height = h * 2, out.tiled = in.tiled;
    out.pixels.resize(static_cast<size_t>(out.width) * out.height);
    // The texels with their surroundings (the repeat or the edge's own, as Image::get gives), and the differences.
    Plane<Pixel> P;
    P.make(w, h);
    for (int y = -kPad; y < h + kPad; ++y) {
        for (int x = -kPad; x < w + kPad; ++x) P(x, y) = in.get(x, y);
    }
    const Differences dp = differences(P, true);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) out.at(2 * x, 2 * y) = P(x, y);
    }
    // The centres between four texels: along one diagonal or the other.
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float back = 0, forward = 0;  // change along "\" and along "/"
            for (int j = y - 1; j <= y + 1; ++j) {
                for (int i = x - 1; i <= x + 1; ++i) {
                    back += dp.back(i, j);
                    forward += dp.forward(i, j);
                }
            }
            out.at(2 * x + 1, 2 * y + 1) =
                choose(cubic(P(x - 1, y - 1), P(x, y), P(x + 1, y + 1), P(x + 2, y + 2)), back,
                       cubic(P(x + 2, y - 1), P(x + 1, y), P(x, y + 1), P(x - 1, y + 2)), forward, P(x, y),
                       P(x + 1, y), P(x, y + 1), P(x + 1, y + 1));
        }
    }
    // The centre to the lower right of texel (x, y), with its surroundings and the differences.
    Plane<Pixel> D;
    D.make(w, h);
    for (int y = -kPad; y < h + kPad; ++y) {
        for (int x = -kPad; x < w + kPad; ++x) {
            int cx = x, cy = y;
            if (in.tiled) {
                cx = ((cx % w) + w) % w, cy = ((cy % h) + h) % h;
            } else {
                cx = std::clamp(cx, 0, w - 1), cy = std::clamp(cy, 0, h - 1);
            }
            D(x, y) = out.at(2 * cx + 1, 2 * cy + 1);
        }
    }
    const Differences dd = differences(D, false);
    // The points between two texels across, and between two down: across or down, with the centres beside them.
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            float across = dp.across(x - 1, y) + dp.across(x, y) + dp.across(x + 1, y) + dd.across(x - 1, y - 1) +
                           dd.across(x, y - 1) + dd.across(x - 1, y) + dd.across(x, y);
            float down = dd.down(x, y - 2) + dd.down(x, y - 1) + dd.down(x, y) + dp.down(x, y - 1) + dp.down(x, y) +
                         dp.down(x + 1, y - 1) + dp.down(x + 1, y);
            out.at(2 * x + 1, 2 * y) = choose(cubic(P(x - 1, y), P(x, y), P(x + 1, y), P(x + 2, y)), across,
                                              cubic(D(x, y - 2), D(x, y - 1), D(x, y), D(x, y + 1)), down, P(x, y),
                                              P(x + 1, y), D(x, y - 1), D(x, y));
            down = dp.down(x, y - 1) + dp.down(x, y) + dp.down(x, y + 1) + dd.down(x - 1, y - 1) + dd.down(x - 1, y) +
                   dd.down(x, y - 1) + dd.down(x, y);
            across = dd.across(x - 2, y) + dd.across(x - 1, y) + dd.across(x, y) + dp.across(x - 1, y) +
                     dp.across(x, y) + dp.across(x - 1, y + 1) + dp.across(x, y + 1);
            out.at(2 * x, 2 * y + 1) = choose(cubic(P(x, y - 1), P(x, y), P(x, y + 1), P(x, y + 2)), down,
                                              cubic(D(x - 2, y), D(x - 1, y), D(x, y), D(x + 1, y)), across, P(x, y),
                                              P(x, y + 1), D(x - 1, y), D(x, y));
        }
    }
    return out;
}

Image half(const Image& in) {
    Image out;
    out.width = std::max(1, in.width / 2), out.height = std::max(1, in.height / 2), out.tiled = in.tiled;
    out.pixels.resize(static_cast<size_t>(out.width) * out.height);
    for (int y = 0; y < out.height; ++y) {
        for (int x = 0; x < out.width; ++x) {
            out.at(x, y) = (in.get(2 * x, 2 * y) + in.get(2 * x + 1, 2 * y) + in.get(2 * x, 2 * y + 1) +
                            in.get(2 * x + 1, 2 * y + 1)) * 0.25f;
        }
    }
    return out;
}

TextureImage to_bgra(const Image& image) {
    TextureImage out;
    out.width = static_cast<uint32_t>(image.width), out.height = static_cast<uint32_t>(image.height);
    out.layout = TextureLayout::Bgra8;
    out.row_pitch = out.width * 4;
    out.data.resize(static_cast<size_t>(out.row_pitch) * out.height);
    for (size_t i = 0; i < image.pixels.size(); ++i) {
        const Pixel& p = image.pixels[i];
        const float a = std::clamp(p.a, 0.0f, 1.0f), k = image.tiled ? 1 : a > 0 ? 1 / a : 0;  // tiled: straight
        const auto byte = [](float v) { return static_cast<uint8_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255)); };
        out.data[i * 4 + 0] = byte(p.b * k);
        out.data[i * 4 + 1] = byte(p.g * k);
        out.data[i * 4 + 2] = byte(p.r * k);
        out.data[i * 4 + 3] = byte(a);
    }
    return out;
}

}  // namespace

namespace {

// The texture as pixels; false for a layout that is not read here.
bool read_image(const TextureImage& image, bool scene, Image& picture) {
    if (image.layout == TextureLayout::Bgra8) {
        picture.width = static_cast<int>(image.width), picture.height = static_cast<int>(image.height);
        picture.pixels.resize(static_cast<size_t>(picture.width) * picture.height);
        for (int y = 0; y < picture.height; ++y) {
            for (int x = 0; x < picture.width; ++x) {
                picture.at(x, y) = from_bgra(image.data.data() + static_cast<size_t>(y) * image.row_pitch + x * 4, scene);
            }
        }
    } else if (image.layout == TextureLayout::Bc1 || image.layout == TextureLayout::Bc2 ||
               image.layout == TextureLayout::Bc3) {
        picture = decode_bc(image, scene);
    } else {
        return false;
    }
    picture.tiled = scene;
    return true;
}

}  // namespace

TextureImage texture_bgra(const TextureImage& image) {
    Image picture;
    if (!read_image(image, true, picture)) {
        TextureImage none;
        none.layout = TextureLayout::Unsupported;
        return none;
    }
    return to_bgra(picture);
}

std::vector<TextureImage> upscale_texture(const TextureImage& image, bool scene, const std::vector<TextureImage>& lower,
                                          bool named) {
    if (image.width < 4 || image.height < 4) return {};
    const uint32_t largest = std::max(image.width, image.height);
    if (largest > 512) return {};
    Image picture;
    if (!read_image(image, scene, picture)) return {};
    const Image original = picture;
    if (image.layout != TextureLayout::Bgra8) soften_block_borders(picture);
    // Four times for the small ones (icons, letters), twice for the larger (the map's tiles): about 1024 at most. The
    // scene's textures twice, four times only the smallest: there are over a thousand of them at once.
    picture = twice(picture);
    std::vector<TextureImage> levels{to_bgra(picture)};
    // The four times larger level goes on top; `picture` stays the twice larger one, which the levels below go on from.
    // A texture the game names (renderer_game_enlarge: MC3's car livery, 256 texels over a whole car) four times too.
    if (largest <= (scene ? 64u : named ? 256u : 128u)) levels.insert(levels.begin(), to_bgra(twice(picture)));
    if (scene) {
        // Below the enlarged levels come the game's own, as they are: from afar the scene looks as it did (the game's
        // lower levels are not its top one made smaller: a road's are smoother and lighter, and with ours made from
        // the top one roads and walls came out dark and noisy). Only from close is the picture new.
        levels.push_back(to_bgra(original));
        picture = original;
        for (const TextureImage& level : lower) {
            Image next;
            if (level.width != static_cast<uint32_t>(std::max(1, picture.width / 2)) ||
                level.height != static_cast<uint32_t>(std::max(1, picture.height / 2)) || !read_image(level, true, next)) {
                break;
            }
            picture = next;
            levels.push_back(to_bgra(picture));
        }
    }
    while (picture.width > 1 || picture.height > 1) {
        picture = half(picture);
        levels.push_back(to_bgra(picture));
    }
    return levels;
}

}  // namespace xport::pc
