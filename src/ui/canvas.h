#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <vector>

typedef struct FT_LibraryRec_* FT_Library;
typedef struct FT_FaceRec_* FT_Face;

namespace carplay {

struct RectF {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float cx() const { return x + w / 2; }
    float cy() const { return y + h / 2; }
    bool contains(float px, float py) const {
        return px >= x && px < x + w && py >= y && py < y + h;
    }
    RectF inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
};

// Straight (non-premultiplied) sRGB color, alpha 0..1.
struct Color {
    float r = 0, g = 0, b = 0, a = 1;
    Color alpha(float k) const { return {r, g, b, a * k}; }
};
constexpr Color rgb(uint32_t hex, float a = 1.0f) {
    return {((hex >> 16) & 255) / 255.0f, ((hex >> 8) & 255) / 255.0f, (hex & 255) / 255.0f, a};
}

// One font face (FreeType) with a glyph cache. Not thread-safe: used by the render thread only.
class Font {
public:
    struct Glyph {
        int w = 0, h = 0, left = 0, top = 0;
        float advance = 0;
        std::vector<uint8_t> cov;
    };

    Font();
    ~Font();
    Font(const Font&) = delete;
    Font& operator=(const Font&) = delete;

    // Tries `preferred` first, then searches `dirs`; needs Chinese glyphs. Simplified Chinese faces
    // win over the Japanese/Korean/Traditional ones, which draw many characters differently.
    bool load(const std::string& preferred,
              const std::vector<std::string>& dirs = {"/usr/share/fonts", "/usr/local/share/fonts"});
    std::string family() const; // empty when nothing is loaded
    const Glyph& glyph(uint32_t cp, float size, bool bold);
    float measure(const std::string& utf8, float size, bool bold = false);
    // Shortens with "…" to fit max_w.
    std::string fit(const std::string& utf8, float size, float max_w, bool bold = false);

private:
    bool try_file(const std::string& path, bool simplified_only);

    FT_Library lib_ = nullptr;
    FT_Face face_ = nullptr;
    std::map<std::tuple<uint32_t, int, bool>, Glyph> cache_;
};

std::vector<uint32_t> utf8_decode(const std::string& s);

// Small anti-aliased software painter: premultiplied RGBA8, rows top to bottom.
class Canvas {
public:
    void resize(int w, int h);
    int width() const { return w_; }
    int height() const { return h_; }
    const uint8_t* data() const { return px_.data(); }

    void clear(); // fully transparent
    void set_clip(const RectF& r);
    void reset_clip();

    // Opaque dithered vertical gradient with a soft light centred at (cx, cy).
    void backdrop(Color top, Color bottom, float cx, float cy, float radius, Color light);
    void round_rect(const RectF& r, float radius, Color c) { round_rect(r, radius, c, c); }
    void round_rect(const RectF& r, float radius, Color left, Color right);
    void round_rect_stroke(const RectF& r, float radius, float width, Color c);
    void circle(float cx, float cy, float radius, Color c);
    void line(float x0, float y0, float x1, float y1, float width, Color c); // round caps

    enum class Align { Left, Center, Right };
    void text(Font& f, const std::string& utf8, float x, float baseline, float size, Color c,
              bool bold = false, Align align = Align::Left);

private:
    void blend(int x, int y, const Color& c, float cov);

    int w_ = 0, h_ = 0;
    int cx0_ = 0, cy0_ = 0, cx1_ = 0, cy1_ = 0;
    std::vector<uint8_t> px_;
};

} // namespace carplay
