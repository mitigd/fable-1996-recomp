/* Native presenter for Fable's 640x480x8 DirectDraw presenter.
 *
 * The guest keeps its plain framebuffer and video pointers (DAT_00446b32 and
 * DAT_00448e50), which point at guest memory allocated here. Presentation
 * state lives on the host: a 640x480 primary image, the decoded MOUSE.SPR
 * cursor atlas, the palette and the dirty/cursor flags. Frames are submitted
 * directly through the shared Vulkan presenter; there are no DirectDraw
 * objects, COM vtables or compatibility surfaces.
 */
#include "overrides.h"
#include "presentation/VulkanPresenter.h"
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

extern "C" uint32_t win32_guest_alloc(Ctx *c, uint32_t sz);

namespace {

constexpr int kWidth = 640;
constexpr int kHeight = 480;
constexpr int kVideoWidth = 320;
constexpr int kVideoHeight = 200;
constexpr int kAtlasWidth = 640;
constexpr int kAtlasHeight = 320;
constexpr int kCursorW = 32;
constexpr int kCursorH = 32;
constexpr int kAtlasCols = 20;
constexpr int kMaxCursors = 200;

constexpr uint32_t kFramebufferPtr = 0x00446b32u;
constexpr uint32_t kVideoFramebufferPtr = 0x00448e50u;
constexpr uint32_t kCursorBackupPtr = 0x00448e54u;
constexpr uint32_t kPaletteAddr = 0x00448a50u;
constexpr uint32_t kCursorTable = 0x00448310u;
constexpr uint32_t kCursorEnabled = 0x00437caeu;
constexpr uint32_t kPresentGuard = 0x00437d04u;
constexpr uint32_t kCursorSprite = 0x0044a622u;
constexpr uint32_t kCursorX = 0x0044a60cu;
constexpr uint32_t kCursorY = 0x0044a60eu;
constexpr uint32_t kDirtyRects = 0x00448e60u;
constexpr uint32_t kDirtyCount = 0x00449ae0u;

struct PresenterState {
    bool initialized = false;
    uint8_t *mem = nullptr;
    uint32_t framebufferGuest = 0;
    uint32_t videoFramebufferGuest = 0;
    uint32_t cursorBackupGuest = 0;
    std::vector<uint8_t> primary = std::vector<uint8_t>(kWidth * kHeight, 0);
    std::vector<uint8_t> atlas = std::vector<uint8_t>(kAtlasWidth * kAtlasHeight, 0);
    uint32_t palette[256] = {};
    int16_t hotspotX[kMaxCursors] = {};
    int16_t hotspotY[kMaxCursors] = {};
    int cursorCount = 0;
    int cursorSprite = -1;
    int cursorMouseX = 0;
    int cursorMouseY = 0;
    bool cursorDirty = false;
    bool dirty = true;
    bool paletteDirty = true;
};

std::mutex g_stateMutex;
std::mutex g_presentMutex;
PresenterState g_state;
std::vector<uint8_t> g_snapshot(kWidth * kHeight);
std::vector<uint8_t> g_bgra(kWidth * kHeight * 4);
uint32_t g_snapshotPalette[256];
uint32_t g_lastPresentMs = 0;

bool valid_guest(Ctx *c, uint32_t addr, uint32_t len) {
    return c && c->mem && addr >= LOW && addr <= c->memsz && len <= c->memsz - addr;
}

uint16_t read_u16(Ctx *c, uint32_t addr) {
    if (!valid_guest(c, addr, 2)) return 0;
    uint16_t v = 0;
    std::memcpy(&v, c->mem + addr, 2);
    return v;
}

uint32_t read_u32(Ctx *c, uint32_t addr) {
    if (!valid_guest(c, addr, 4)) return 0;
    uint32_t v = 0;
    std::memcpy(&v, c->mem + addr, 4);
    return v;
}

uint32_t ticks_ms() {
    using namespace std::chrono;
    return static_cast<uint32_t>(duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count());
}

void reset_palette_locked() {
    std::memset(g_state.palette, 0, sizeof g_state.palette);
    for (uint32_t &entry : g_state.palette) entry = 0xff000000u;
    g_state.paletteDirty = true;
}

void ensure_buffers_locked(Ctx *c) {
    if (!g_state.framebufferGuest) {
        uint32_t fb = win32_guest_alloc(c, kWidth * kHeight);
        uint32_t video = win32_guest_alloc(c, kVideoWidth * kVideoHeight);
        uint32_t backup = win32_guest_alloc(c, kAtlasWidth * kAtlasHeight);
        if (!fb || !video || !backup) {
            std::fprintf(stderr, "[Fable/native presenter] buffer allocation failed\n");
            return;
        }
        g_state.framebufferGuest = fb;
        g_state.videoFramebufferGuest = video;
        g_state.cursorBackupGuest = backup;
        st(c, kFramebufferPtr, fb, 4);
        st(c, kVideoFramebufferPtr, video, 4);
        st(c, kCursorBackupPtr, backup, 4);
    }
    g_state.mem = c->mem;
}

void composite_cursor_locked(uint8_t *dst) {
    if (!g_state.mem) return;
    // Cursor visibility is the guest's cursor-enabled flag.
    uint32_t enabled = 0;
    std::memcpy(&enabled, g_state.mem + kCursorEnabled, 4);
    if (!enabled || g_state.cursorCount <= 0 || g_state.cursorSprite < 0 ||
        g_state.cursorSprite >= g_state.cursorCount) {
        return;
    }
    const int idx = g_state.cursorSprite;
    const int hotX = g_state.hotspotX[idx];
    const int hotY = g_state.hotspotY[idx];
    const int dx = g_state.cursorMouseX - hotX;
    const int dy = g_state.cursorMouseY - hotY;
    const int col = idx % kAtlasCols;
    const int row = idx / kAtlasCols;
    const int srcX = col * kCursorW;
    const int srcY = row * kCursorH;
    const uint8_t *atlas = g_state.atlas.data();
    for (int y = 0; y < kCursorH; ++y) {
        const int py = dy + y;
        if (py < 0 || py >= kHeight) continue;
        const uint8_t *srcRow = atlas + (srcY + y) * kAtlasWidth + srcX;
        uint8_t *dstRow = dst + py * kWidth;
        for (int x = 0; x < kCursorW; ++x) {
            const int px = dx + x;
            if (px < 0 || px >= kWidth) continue;
            const uint8_t p = srcRow[x];
            if (p != 0) dstRow[px] = p; // color key 0 is transparent
        }
    }
}

void present_now(bool throttle) {
    if (!g_state.initialized) return;

    std::unique_lock<std::mutex> presentLock(g_presentMutex, std::defer_lock);
    if (throttle) {
        if (!presentLock.try_lock()) return;
        const uint32_t now = ticks_ms();
        if (g_lastPresentMs && now - g_lastPresentMs < 15u) return;
    } else {
        presentLock.lock();
    }

    bool hasFrame = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (!g_state.initialized) return;
        if (g_state.dirty || g_state.paletteDirty || g_state.cursorDirty) {
            std::memcpy(g_snapshot.data(), g_state.primary.data(), g_snapshot.size());
            std::memcpy(g_snapshotPalette, g_state.palette, sizeof g_snapshotPalette);
            composite_cursor_locked(g_snapshot.data());
            g_state.dirty = false;
            g_state.paletteDirty = false;
            g_state.cursorDirty = false;
            hasFrame = true;
        }
    }
    if (!hasFrame) return;

    g_lastPresentMs = ticks_ms();
    if (g_vulkanPresenter.PresentRawSurface(
            g_snapshot.data(), g_snapshotPalette,
            kWidth, kHeight, kWidth, 8,
            0, 0, 0, true, true)) {
        return;
    }

    // CPU fallback if the GPU compute pipeline is unavailable.
    for (int i = 0; i < kWidth * kHeight; ++i) {
        const uint32_t c = g_snapshotPalette[g_snapshot[i]];
        g_bgra[(size_t)i * 4 + 0] = (uint8_t)(c & 0xffu);
        g_bgra[(size_t)i * 4 + 1] = (uint8_t)((c >> 8) & 0xffu);
        g_bgra[(size_t)i * 4 + 2] = (uint8_t)((c >> 16) & 0xffu);
        g_bgra[(size_t)i * 4 + 3] = 0xff;
    }
    g_vulkanPresenter.PresentBGRA(g_bgra.data(), kWidth, kHeight, kWidth * 4, true);
}

void clear_primary_locked() {
    std::fill(g_state.primary.begin(), g_state.primary.end(), 0);
    g_state.dirty = true;
}

void copy_framebuffer_rect_locked(const uint8_t *framebuffer, int x, int y, int w, int h) {
    if (!framebuffer || w <= 0 || h <= 0) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(kWidth, x + w);
    const int y1 = std::min(kHeight, y + h);
    if (x1 <= x0 || y1 <= y0) return;
    for (int py = y0; py < y1; ++py) {
        std::memcpy(g_state.primary.data() + (size_t)py * kWidth + x0,
                    framebuffer + (size_t)py * kWidth + x0,
                    (size_t)(x1 - x0));
    }
    g_state.dirty = true;
}

void video_blit_locked(const uint8_t *video, int x, int y, int w, int h) {
    if (!video || w <= 0 || h <= 0) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(kWidth, x + w);
    const int y1 = std::min(kHeight, y + h);
    const int sx0 = std::max(0, x0 - x);
    const int sy0 = std::max(0, y0 - y);
    const int sw = std::min(x1 - x0, kVideoWidth - sx0);
    const int sh = std::min(y1 - y0, kVideoHeight - sy0);
    if (sw <= 0 || sh <= 0) return;
    for (int row = 0; row < sh; ++row) {
        std::memcpy(g_state.primary.data() + (size_t)(y0 + row) * kWidth + x0,
                    video + (size_t)(sy0 + row) * kVideoWidth + sx0,
                    (size_t)sw);
    }
    g_state.dirty = true;
}

void append_dirty_rect(Ctx *c, uint32_t ptr, int count) {
    if (!valid_guest(c, ptr, (uint32_t)count * 8u)) return;
    for (int i = 0; i < count; ++i) {
        const uint32_t at = ptr + (uint32_t)i * 8u;
        const int16_t x = (int16_t)read_u16(c, at + 0);
        const int16_t y = (int16_t)read_u16(c, at + 2);
        const int16_t w = (int16_t)read_u16(c, at + 4);
        const int16_t h = (int16_t)read_u16(c, at + 6);
        copy_framebuffer_rect_locked(g_state.mem ? g_state.mem + g_state.framebufferGuest : nullptr,
                                     x, y, w, h);
    }
}

void present_dirty_rects(Ctx *c, uint32_t rectPtr, int count) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (!g_state.initialized) return;
        // Refresh the optional software cursor from the game's current globals.
        g_state.cursorSprite = (int16_t)read_u16(c, kCursorSprite);
        g_state.cursorMouseX = (int16_t)read_u16(c, kCursorX);
        g_state.cursorMouseY = (int16_t)read_u16(c, kCursorY);
        g_state.cursorDirty = true;
        if (count > 0) append_dirty_rect(c, rectPtr, count);
    }
    present_now(false);
}

void set_palette_entries(Ctx *c, int start, int count, uint32_t source) {
    if (count <= 0) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    const int end = std::min(256, start + count);
    for (int i = std::max(0, start); i < end; ++i) {
        const uint32_t src = source + (uint32_t)(i - start) * 3u;
        if (!valid_guest(c, src, 3)) break;
        const uint8_t r = (uint8_t)(c->mem[src + 0] << 2);
        const uint8_t g = (uint8_t)(c->mem[src + 1] << 2);
        const uint8_t b = (uint8_t)(c->mem[src + 2] << 2);
        const uint32_t dst = kPaletteAddr + (uint32_t)i * 4u;
        if (valid_guest(c, dst, 3)) {
            c->mem[dst + 0] = r;
            c->mem[dst + 1] = g;
            c->mem[dst + 2] = b;
        }
        g_state.palette[i] = 0xff000000u | ((uint32_t)b << 16) |
                             ((uint32_t)g << 8) | r;
    }
    g_state.paletteDirty = true;
}

void update_cursor(int sprite, int mouseX, int mouseY, bool present) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (!g_state.initialized) return;
        if (g_state.cursorSprite != sprite || g_state.cursorMouseX != mouseX ||
            g_state.cursorMouseY != mouseY) {
            g_state.cursorSprite = sprite;
            g_state.cursorMouseX = mouseX;
            g_state.cursorMouseY = mouseY;
            g_state.cursorDirty = true;
        }
    }
    if (present) present_now(true);
}

void cursor_atlas_load(Ctx *c, uint32_t source, int count) {
    if (!valid_guest(c, source + 6u, 0)) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (!g_state.initialized) return;
    std::fill(g_state.atlas.begin(), g_state.atlas.end(), 0);
    std::memset(g_state.hotspotX, 0, sizeof g_state.hotspotX);
    std::memset(g_state.hotspotY, 0, sizeof g_state.hotspotY);
    const int n = std::clamp(count, 0, kMaxCursors);
    uint32_t src = source + 6u;
    for (int i = 0; i < n; ++i) {
        if (!valid_guest(c, src, 4u + kCursorW * kCursorH)) break;
        const int16_t hotX = (int16_t)read_u16(c, src);
        const int16_t hotY = (int16_t)read_u16(c, src + 2u);
        g_state.hotspotX[i] = hotX;
        g_state.hotspotY[i] = hotY;
        const uint32_t table = kCursorTable + (uint32_t)i * 4u;
        if (valid_guest(c, table, 4)) {
            std::memcpy(c->mem + table, &hotX, 2);
            std::memcpy(c->mem + table + 2, &hotY, 2);
        }
        src += 4u;
        const int col = i % kAtlasCols;
        const int row = i / kAtlasCols;
        for (int y = 0; y < kCursorH; ++y) {
            std::memcpy(g_state.atlas.data() +
                            ((size_t)row * kCursorH + y) * kAtlasWidth +
                            (size_t)col * kCursorW,
                        c->mem + src + (uint32_t)y * kCursorW,
                        kCursorW);
        }
        src += kCursorW * kCursorH;
    }
    g_state.cursorCount = n;
    if (g_state.cursorBackupGuest &&
        valid_guest(c, g_state.cursorBackupGuest, (uint32_t)g_state.atlas.size())) {
        std::memcpy(c->mem + g_state.cursorBackupGuest, g_state.atlas.data(),
                    g_state.atlas.size());
    }
    g_state.cursorDirty = true;
}

} // namespace

void ovr_fable_00402181(Ctx *c) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    ensure_buffers_locked(c);
    if (!g_state.framebufferGuest) {
        fl_return(c, 0, 0);
        return;
    }
    std::fill(g_state.primary.begin(), g_state.primary.end(), 0);
    std::fill(g_state.atlas.begin(), g_state.atlas.end(), 0);
    std::memset(g_state.hotspotX, 0, sizeof g_state.hotspotX);
    std::memset(g_state.hotspotY, 0, sizeof g_state.hotspotY);
    g_state.cursorCount = 0;
    g_state.cursorSprite = -1;
    g_state.cursorMouseX = 0;
    g_state.cursorMouseY = 0;
    g_state.cursorDirty = false;
    g_state.dirty = true;
    reset_palette_locked();
    g_state.initialized = true;
    if (valid_guest(c, kPaletteAddr, 1024)) {
        std::memset(c->mem + kPaletteAddr, 0, 1024);
    }
    // Clear the old DirectDraw object slots; nothing in this port creates them.
    for (uint32_t addr : {0x00437cdcu, 0x00437ce0u, 0x00437ce8u, 0x00437cecu,
                          0x00437cf0u, 0x00437cf4u, 0x00437cf8u}) {
        if (valid_guest(c, addr, 4)) st(c, addr, 0, 4);
    }
    if (valid_guest(c, kPresentGuard, 4)) st(c, kPresentGuard, 0, 4);
    fl_native_presenter_set_active(1);
    fl_return(c, 1, 0);
}

void ovr_fable_00402562(Ctx *c) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_state.initialized = false;
        g_state.cursorCount = 0;
        g_state.dirty = false;
        g_state.paletteDirty = false;
        g_state.cursorDirty = false;
    }
    fl_native_presenter_set_active(0);
    for (uint32_t addr : {0x00437cdcu, 0x00437ce0u, 0x00437ce8u, 0x00437cecu,
                          0x00437cf0u, 0x00437cf4u, 0x00437cf8u}) {
        if (valid_guest(c, addr, 4)) st(c, addr, 0, 4);
    }
    fl_return(c, 0, 0);
}

void ovr_fable_00402676(Ctx *c) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (valid_guest(c, kPaletteAddr, 1024)) {
        std::memset(c->mem + kPaletteAddr, 0, 1024);
    }
    reset_palette_locked();
    fl_return(c, 1, 0);
}

void ovr_fable_00402727(Ctx *c) {
    set_palette_entries(c, (int32_t)c->r[EAX], (int32_t)c->r[EDX], c->r[EBX]);
    fl_return(c, 0, 0);
}

void ovr_fable_00402830(Ctx *c) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized) clear_primary_locked();
    }
    present_now(false);
    fl_return(c, 0, 0);
}

void ovr_fable_004028a9(Ctx *c) {
    const int x = (int32_t)c->r[EDX];
    const int y = (int32_t)c->r[EBX];
    const int w = (int32_t)c->r[ECX];
    const int h = (int32_t)FL_ARG(c, 0);
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized && g_state.mem) {
            copy_framebuffer_rect_locked(g_state.mem + g_state.framebufferGuest, x, y, w, h);
        }
    }
    present_now(false);
    fl_return(c, 0, 2);
}

void ovr_fable_00402950(Ctx *c) {
    uint32_t ptr = 0;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        ensure_buffers_locked(c);
        ptr = g_state.videoFramebufferGuest;
    }
    fl_return(c, ptr, 0);
}

void ovr_fable_00402981(Ctx *c) {
    const int x = (int32_t)c->r[EAX];
    const int y = (int32_t)c->r[EDX];
    const int w = (int32_t)c->r[EBX];
    const int h = (int32_t)c->r[ECX];
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized && g_state.mem) {
            video_blit_locked(g_state.mem + g_state.videoFramebufferGuest, x, y, w, h);
        }
    }
    present_now(false);
    fl_return(c, 0, 0);
}

void ovr_fable_00402a41(Ctx *c) {
    const uint32_t rectPtr = c->r[EAX];
    const int count = (int32_t)c->r[EDX];
    if (valid_guest(c, kPresentGuard, 4)) st(c, kPresentGuard, 1, 4);
    present_dirty_rects(c, rectPtr, count);
    if (valid_guest(c, kPresentGuard, 4)) st(c, kPresentGuard, 0, 4);
    fl_return(c, 0, 0);
}

void ovr_fable_00402be7(Ctx *c) {
    cursor_atlas_load(c, c->r[EAX], (int32_t)c->r[EDX]);
    fl_return(c, 0, 0);
}

void ovr_fable_00402d65(Ctx *c) {
    update_cursor((int32_t)c->r[EAX], (int32_t)c->r[EDX], (int32_t)c->r[EBX], true);
    fl_return(c, 0, 0);
}

void ovr_fable_00403017(Ctx *c) {
    update_cursor((int32_t)c->r[EAX], (int32_t)c->r[EDX], (int32_t)c->r[EBX], false);
    fl_return(c, 0, 0);
}

void ovr_fable_004032be(Ctx *c) {
    // The software cursor is composited as an overlay during presentation.
    fl_return(c, 0, 0);
}

void ovr_fable_00403369(Ctx *c) {
    // Cursor state never mutates the framebuffer; nothing to restore.
    fl_return(c, 0, 0);
}

void ovr_fable_00403728(Ctx *c) {
    present_now(false);
    fl_return(c, 0, 0);
}

void ovr_fable_00403747(Ctx *c) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        ensure_buffers_locked(c);
    }
    fl_return(c, 1, 0);
}

void ovr_fable_00403a3a(Ctx *c) {
    fl_return(c, 0, 0);
}

void ovr_fable_00403acd(Ctx *c) {
    fl_return(c, 0, 0);
}

void ovr_fable_00403b6e(Ctx *c) {
    set_palette_entries(c, (int32_t)c->r[EAX], (int32_t)c->r[EDX], c->r[EBX]);
    fl_return(c, 0, 0);
}

void ovr_fable_00403bc8(Ctx *c) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized) clear_primary_locked();
    }
    present_now(false);
    fl_return(c, 0, 0);
}

void ovr_fable_00403c1b(Ctx *c) {
    const uint32_t count = read_u32(c, kDirtyCount);
    const uint32_t at = kDirtyRects + count * 8u;
    if (valid_guest(c, at, 8)) {
        const uint16_t x = (uint16_t)c->r[EAX];
        const uint16_t y = (uint16_t)c->r[EDX];
        const uint16_t w = (uint16_t)c->r[EBX];
        const uint16_t h = (uint16_t)c->r[ECX];
        std::memcpy(c->mem + at + 0, &x, 2);
        std::memcpy(c->mem + at + 2, &y, 2);
        std::memcpy(c->mem + at + 4, &w, 2);
        std::memcpy(c->mem + at + 6, &h, 2);
        if (valid_guest(c, kDirtyCount, 4)) st(c, kDirtyCount, count + 1u, 4);
    }
    fl_return(c, 0, 0);
}

void ovr_fable_00403c9e(Ctx *c) {
    const uint32_t count = read_u32(c, kDirtyCount);
    present_dirty_rects(c, kDirtyRects, (int32_t)count);
    if (valid_guest(c, kDirtyCount, 4)) st(c, kDirtyCount, 0, 4);
    fl_return(c, 0, 0);
}

void ovr_fable_00403d00(Ctx *c) {
    // Caller ABI: EDX=width, EBX=height, ECX=x, stack[0]=y, stack[1]=unused.
    const int x = (int32_t)c->r[ECX];
    const int y = (int32_t)FL_ARG(c, 0);
    const int w = (int32_t)c->r[EDX];
    const int h = (int32_t)c->r[EBX];
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized && g_state.mem) {
            copy_framebuffer_rect_locked(g_state.mem + g_state.framebufferGuest, x, y, w, h);
        }
    }
    present_now(false);
    fl_return(c, 0, 2);
}

void ovr_fable_00403d42(Ctx *c) {
    // Caller ABI: EAX=width, EDX=height, EBX=x, ECX=y.
    const int x = (int32_t)c->r[EBX];
    const int y = (int32_t)c->r[ECX];
    const int w = (int32_t)c->r[EAX];
    const int h = (int32_t)c->r[EDX];
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_state.initialized && g_state.mem) {
            video_blit_locked(g_state.mem + g_state.videoFramebufferGuest, x, y, w, h);
        }
    }
    present_now(false);
    fl_return(c, 0, 0);
}
