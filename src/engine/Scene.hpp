#pragma once
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "AssetStore.hpp"
#include "core/UI.hpp"

// A script variable shown in the Inspector (declared in the script with public("name", default))
struct Var {
    std::string name;
    char        type   = 'n';   // 'n' number, 'b' boolean, 's' text, 'o' object (text = the object's name)
    float       number = 0;     // numbers, and booleans as 0 / 1
    std::string text;

    bool operator==(const Var&) const = default;
};

inline const Var* findVar(const std::vector<Var>& vars, std::string_view name) {
    for (const Var& v : vars) if (v.name == name) return &v;
    return nullptr;
}

inline void setVar(std::vector<Var>& vars, const Var& value) {
    for (Var& v : vars) if (v.name == value.name) { v = value; return; }
    vars.push_back(value);
}

struct Entity {
    std::string name;

    // Transform
    float x = 0, y = 0;     // the CENTER of the object; keep x and y together (the Inspector edits them as a pair)
    float rotation = 0;     // degrees, clockwise
    float sx = 1, sy = 1;   // scale; keep sx and sy together

    // Sprite Renderer
    bool        visible = true;
    std::string sprite;                   // asset name (see AssetStore), empty = none
    bool        flipX = false, flipY = false;
    int         front  = 0;               // which side of the artwork is the front: 0 right, 1 up, 2 left, 3 down
    int         zIndex = 0;               // higher = drawn on top
    float       tint[4] = {1, 1, 1, 1};   // red, green, blue, alpha (0..1)

    // Camera
    bool  camera = false;                 // this object is a camera
    bool  cameraPhysics = false;          // Process: false = Normal, true = Physics (smoothed between fixed steps)
    float zoom   = 1;                     // 2 = twice as close
    float background[3] = {24 / 255.0f, 24 / 255.0f, 34 / 255.0f};   // shown where nothing is drawn

    // Script
    std::string      script;              // asset name of a .lua file, empty = none
    std::vector<Var> vars;                // values of the script's public variables that were changed

    bool operator==(const Entity&) const = default;
};

struct Scene {
    // Where and how to draw the scene into a render target
    struct Frame {
        float scale  = 1;          // render pixels per world unit
        float ox = 0, oy = 0;      // render position of world point (0, 0)
        bool  editor = false;      // also draw editor-only things: placeholders, selection, arrows, camera frames
        float viewW = 320, viewH = 180;   // the game screen in world units at zoom 1 (for camera frames)
    };

    std::vector<Entity> entities;
    std::vector<int>    selection;   // indices into `entities`, ascending
    int                 active = -1; // the one the Inspector shows (always inside `selection`)
    const AssetStore*   assets = nullptr;

    // ---- selection ----
    bool hasSelection() const { return !selection.empty(); }
    bool isSelected(int i) const { return std::binary_search(selection.begin(), selection.end(), i); }

    void select(int i) {
        selection.clear();
        active = -1;
        if (valid(i)) { selection.push_back(i); active = i; }
    }

    void toggle(int i) {
        if (!valid(i)) return;
        auto it = std::lower_bound(selection.begin(), selection.end(), i);
        if (it != selection.end() && *it == i) {
            selection.erase(it);
            if (active == i) active = selection.empty() ? -1 : selection.back();
        } else {
            selection.insert(it, i);
            active = i;
        }
    }

    void selectRange(int a, int b) {
        if (!valid(a)) { select(b); return; }
        selection.clear();
        for (int i = std::min(a, b); i <= std::max(a, b); ++i) selection.push_back(i);
        active = b;
    }

    void selectAll() {
        selection.clear();
        for (int i = 0; i < int(entities.size()); ++i) selection.push_back(i);
        active = selection.empty() ? -1 : selection.back();
    }

    // Replace the selection (duplicates and bad indices are dropped)
    void setSelection(std::vector<int> s, int prefer = -1) {
        std::sort(s.begin(), s.end());
        s.erase(std::unique(s.begin(), s.end()), s.end());
        std::erase_if(s, [&](int i) { return !valid(i); });
        selection = std::move(s);
        active = isSelected(prefer) ? prefer : (selection.empty() ? -1 : selection.back());
    }

    // ---- editing ----
    void add(std::string name, float x, float y, std::string sprite) {
        Entity e;
        e.name   = std::move(name);
        e.x      = x;
        e.y      = y;
        e.sprite = std::move(sprite);
        entities.push_back(std::move(e));
    }

    void removeSelected() {
        for (auto it = selection.rbegin(); it != selection.rend(); ++it)
            entities.erase(entities.begin() + *it);
        select(-1);
    }

    void duplicateSelected() {
        std::vector<int> created;
        for (int i : selection) {
            Entity copy = entities[i];
            copy.name += " Copy";
            copy.x += 8;
            copy.y += 8;
            entities.push_back(copy);
            created.push_back(int(entities.size()) - 1);
        }
        if (!created.empty()) setSelection(created, created.back());
    }

    // The camera the Game view uses: the first camera in the list, or -1
    int mainCamera() const { return mainCamera(entities); }

    static int mainCamera(const std::vector<Entity>& list) {
        for (int i = 0; i < int(list.size()); ++i)
            if (list[i].camera) return i;
        return -1;
    }

    // Box in scene units, unrotated (position is the center)
    SDL_FRect bounds(const Entity& e) const {
        const SDL_FPoint s = assets ? assets->size(e.sprite) : SDL_FPoint{16, 16};
        const float w = s.x * e.sx, h = s.y * e.sy;
        return {std::round(e.x - w / 2), std::round(e.y - h / 2), w, h};
    }

    // Rotate a vector clockwise (y points down, like SDL)
    static SDL_FPoint rotate(float dx, float dy, float degrees) {
        const float a = degrees * std::numbers::pi_v<float> / 180.0f;
        const float c = std::cos(a), s = std::sin(a);
        return {dx * c - dy * s, dx * s + dy * c};
    }

    // The direction the front of the sprite points in (a unit vector): the chosen front side,
    // mirrored by the flips, then turned by the rotation
    static SDL_FPoint look(const Entity& e) {
        static constexpr SDL_FPoint sides[4] = {{1, 0}, {0, -1}, {-1, 0}, {0, 1}};
        SDL_FPoint f = sides[std::clamp(e.front, 0, 3)];
        if (e.flipX) f.x = -f.x;
        if (e.flipY) f.y = -f.y;
        return rotate(f.x, f.y, e.rotation);
    }

    // Indices from the bottom-most to the top-most entity (Z-Index, then list order)
    std::vector<int> drawOrder() const { return drawOrder(entities); }

    static std::vector<int> drawOrder(const std::vector<Entity>& list) {
        std::vector<int> order(list.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(),
                         [&](int a, int b) { return list[a].zIndex < list[b].zIndex; });
        return order;
    }

    // Topmost visible entity under a scene-space point (respects rotation and scale), or -1
    int pick(float x, float y) const {
        const std::vector<int> order = drawOrder();
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            const Entity& e = entities[*it];
            if (!e.visible) continue;
            const SDL_FRect  b = bounds(e);
            const SDL_FPoint p = rotate(x - (b.x + b.w / 2), y - (b.y + b.h / 2), -e.rotation);
            if (std::abs(p.x) <= b.w / 2 && std::abs(p.y) <= b.h / 2) return *it;
        }
        return -1;
    }

    // Every entity that touches a scene-space rectangle
    std::vector<int> inRect(float x0, float y0, float x1, float y1) const {
        std::vector<int> hits;
        for (int i = 0; i < int(entities.size()); ++i) {
            const Entity&   e = entities[i];
            const SDL_FRect b = bounds(e);
            const float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
            float minX = 1e9f, maxX = -1e9f, minY = 1e9f, maxY = -1e9f;
            for (float kx : {-0.5f, 0.5f})
                for (float ky : {-0.5f, 0.5f}) {
                    const SDL_FPoint q = rotate(kx * b.w, ky * b.h, e.rotation);
                    minX = std::min(minX, cx + q.x);  maxX = std::max(maxX, cx + q.x);
                    minY = std::min(minY, cy + q.y);  maxY = std::max(maxY, cy + q.y);
                }
            if (maxX >= x0 && minX <= x1 && maxY >= y0 && minY <= y1) hits.push_back(i);
        }
        return hits;
    }

    void draw(SDL_Renderer* r, const Frame& f) const { draw(r, f, entities); }

    // Draws `list` (same objects as `entities`, possibly with smoothed positions)
    void draw(SDL_Renderer* r, const Frame& f, const std::vector<Entity>& list) const {
        for (int i : drawOrder(list)) {
            const Entity& e = list[i];
            if (!e.visible) continue;
            const SDL_FRect dst = toPixels(bounds(e), f);
            SDL_Texture* tex = assets ? assets->texture(e.sprite) : nullptr;

            if (tex) {
                SDL_SetTextureColorModFloat(tex, e.tint[0], e.tint[1], e.tint[2]);
                SDL_SetTextureAlphaModFloat(tex, e.tint[3]);
                SDL_RenderTextureRotated(r, tex, nullptr, &dst, e.rotation, nullptr, flipOf(e));
                SDL_SetTextureColorModFloat(tex, 1, 1, 1);   // the Assets panel shares this texture
                SDL_SetTextureAlphaModFloat(tex, 1);
            } else if (f.editor) {
                quad(r, dst, e.rotation, 0, e.sprite.empty() ? UI::dim : UI::error);   // no sprite / missing asset
            }
        }
        if (!f.editor) return;

        // Editor-only things go on top of everything
        const int main = mainCamera(list);
        for (int i = 0; i < int(list.size()); ++i)
            if (list[i].camera) cameraFrame(r, list[i], f, i == main);

        for (int i = 0; i < int(list.size()); ++i) {
            if (!isSelected(i)) continue;
            const Entity&   e   = list[i];
            const SDL_FRect dst = toPixels(bounds(e), f);
            quad(r, dst, e.rotation, 1, UI::accent);
            quad(r, dst, e.rotation, 2, UI::accent);
            arrow(r, dst, look(e), UI::warn);
        }
    }

    // ---- play mode: the scene is saved on Play and restored on Stop ----
    bool isPlaying() const { return playing; }

    void beginPlay() {
        commitIfChanged();
        playBackup = entities;
        playing    = true;
    }

    void endPlay() {
        entities = std::move(playBackup);
        playBackup.clear();
        playing = false;
        setSelection(selection, active);
    }

    // ---- history (snapshots of `entities`) ----
    bool canUndo() const { return !playing && !undoStack.empty(); }
    bool canRedo() const { return !playing && !redoStack.empty(); }

    // Call once after building the initial scene
    void resetHistory() {
        baseline = entities;
        undoStack.clear();
        redoStack.clear();
    }

    // Call every frame while nothing is being dragged or typed
    void commitIfChanged() {
        if (playing || entities == baseline) return;
        undoStack.push_back(baseline);
        if (undoStack.size() > 100) undoStack.erase(undoStack.begin());
        baseline = entities;
        redoStack.clear();
    }

    void undo() {
        if (playing) return;
        commitIfChanged();
        if (undoStack.empty()) return;
        redoStack.push_back(entities);
        entities = undoStack.back();
        undoStack.pop_back();
        baseline = entities;
        setSelection(selection, active);
    }

    void redo() {
        if (playing) return;
        commitIfChanged();
        if (redoStack.empty()) return;
        undoStack.push_back(entities);
        entities = redoStack.back();
        redoStack.pop_back();
        baseline = entities;
        setSelection(selection, active);
    }

private:
    bool valid(int i) const { return i >= 0 && i < int(entities.size()); }

    static SDL_FRect toPixels(const SDL_FRect& b, const Frame& f) {
        return {b.x * f.scale + f.ox, b.y * f.scale + f.oy, b.w * f.scale, b.h * f.scale};
    }

    static SDL_FlipMode flipOf(const Entity& e) {
        return static_cast<SDL_FlipMode>((e.flipX ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE) |
                                         (e.flipY ? SDL_FLIP_VERTICAL : SDL_FLIP_NONE));
    }

    // What a camera sees: the game screen, made smaller by the zoom
    static void cameraFrame(SDL_Renderer* r, const Entity& e, const Frame& f, bool isMain) {
        const float w = f.viewW / e.zoom, h = f.viewH / e.zoom;
        const SDL_FRect box{(e.x - w / 2) * f.scale + f.ox, (e.y - h / 2) * f.scale + f.oy, w * f.scale, h * f.scale};
        UI::outline(r, box, isMain ? UI::fg : UI::dim);
    }

    // A rotated rectangle outline, `grow` pixels outside the box
    static void quad(SDL_Renderer* r, const SDL_FRect& d, float degrees, float grow, SDL_Color c) {
        UI::color(r, c);
        const float cx = d.x + d.w / 2, cy = d.y + d.h / 2;
        const float hw = d.w / 2 + grow, hh = d.h / 2 + grow;
        const SDL_FPoint corners[4] = {{-hw, -hh}, {hw, -hh}, {hw, hh}, {-hw, hh}};
        SDL_FPoint pts[5];
        for (int k = 0; k < 4; ++k) {
            const SDL_FPoint q = rotate(corners[k].x, corners[k].y, degrees);
            pts[k] = {cx + q.x, cy + q.y};
        }
        pts[4] = pts[0];
        SDL_RenderLines(r, pts, 5);
    }

    // A line from the center of the box in direction `dir`, with an arrow head
    static void arrow(SDL_Renderer* r, const SDL_FRect& d, SDL_FPoint dir, SDL_Color c) {
        UI::color(r, c);
        const float      len = std::max(d.w, d.h) / 2 + 10;
        const SDL_FPoint from{d.x + d.w / 2, d.y + d.h / 2};
        const SDL_FPoint tip{from.x + dir.x * len, from.y + dir.y * len};
        const SDL_FPoint a = rotate(-dir.x * 6, -dir.y * 6, 30);
        const SDL_FPoint b = rotate(-dir.x * 6, -dir.y * 6, -30);
        const SDL_FPoint pts[5] = {from, tip, {tip.x + a.x, tip.y + a.y}, tip, {tip.x + b.x, tip.y + b.y}};
        SDL_RenderLines(r, pts, 5);
    }

    bool                             playing = false;
    std::vector<Entity>              playBackup;
    std::vector<Entity>              baseline;
    std::vector<std::vector<Entity>> undoStack, redoStack;
};