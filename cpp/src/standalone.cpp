/*
 * MonkSynth Standalone — plays the synth without a DAW.
 * Win32 + GDI+ window, miniaudio for audio output.
 * On first run, prompts for the Delay Lama DLL to extract the classic theme.
 * Keyboard acts as a piano; mouse XY pad controls pitch/vowel.
 */

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

extern "C" {
#include "synth.h"
}

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <objbase.h>

#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comdlg32.lib")

#include <gdiplus.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace fs = std::filesystem;

// --- Globals ---
static MonkSynthEngine* g_synth = nullptr;
static ma_device g_device;
static ULONG_PTR g_gdiplusToken;

// Theme images (loaded via GDI+)
static Gdiplus::Bitmap* g_bgBitmap = nullptr;
static Gdiplus::Bitmap* g_monkStrip = nullptr;
static Gdiplus::Bitmap* g_knobLeft = nullptr;
static Gdiplus::Bitmap* g_knobRight = nullptr;
static Gdiplus::Bitmap* g_faderHandle = nullptr;
static Gdiplus::Bitmap* g_faderSmDown = nullptr;
static Gdiplus::Bitmap* g_faderSmRight = nullptr;
static bool g_hasTheme = false;

// XY pad state
static bool g_mouseDown = false;
static float g_xNorm = 0.5f;
static float g_yNorm = 0.5f;

// Synth parameters (0-1)
static float g_vowel = 0.5f;
static float g_portTime = 0.5f;
static float g_headSize = 0.5f;
static float g_delayMix = 0.3f;

// Monk animation
static bool g_noteActive = false;
static int g_idleFrame = 5;
static int g_idleTick = 0;
static int g_shufflePos = 0;
enum IdlePhase { kHold, kShuffle };
static IdlePhase g_idlePhase = kHold;
static const int kShuffleSeq[] = {5,3,4,3,2,1,0,1, 5,3,4,3,5,1,0,1, 2,3,4,3,5,1,0,1};

// Knob drag state
enum DragTarget { kDragNone, kDragXYPad, kDragKnobLeft, kDragKnobRight, kDragDelay };
static DragTarget g_dragTarget = kDragNone;
static int g_dragStartY = 0;
static float g_dragStartVal = 0.0f;

// Layout (matches editor.uidesc)
static const int WIN_W = 360;
static const int WIN_H = 510;
static const int MONK_X = 22, MONK_Y = 4, MONK_W = 311, MONK_H = 311;
static const int XY_X = 96, XY_Y = 362, XY_W = 165, XY_H = 80;
static const int KNOB_L_X = 21, KNOB_L_Y = 448, KNOB_SZ = 50;
static const int KNOB_R_X = 293, KNOB_R_Y = 447;
static const int DELAY_X = 102, DELAY_Y = 479, DELAY_W = 155, DELAY_H = 22;

// Sprite sheet constants
static const int FRAME_W = 311, FRAME_H = 311;
static const int STRIP_COL_W = 314;
static const int STRIP_ROWS = 6, STRIP_COLS = 5;

// Keyboard-to-MIDI mapping
static int vkeyToMidi(WPARAM vk) {
    switch (vk) {
        case 'Z': return 48; case 'S': return 49; case 'X': return 50;
        case 'D': return 51; case 'C': return 52; case 'V': return 53;
        case 'G': return 54; case 'B': return 55; case 'H': return 56;
        case 'N': return 57; case 'J': return 58; case 'M': return 59;
        case 'Q': return 60; case '2': return 61; case 'W': return 62;
        case '3': return 63; case 'E': return 64; case 'R': return 65;
        case '5': return 66; case 'T': return 67; case '6': return 68;
        case 'Y': return 69; case '7': return 70; case 'U': return 71;
        case 'I': return 72;
        default: return -1;
    }
}
static bool g_keyHeld[128] = {};
static int g_midiNoteCount = 0;

// --- Audio callback ---
static void audioCallback(ma_device*, void* output, const void*, ma_uint32 frameCount) {
    if (!g_synth) { memset(output, 0, frameCount * 2 * sizeof(float)); return; }
    float* out = (float*)output;
    const ma_uint32 CHUNK = 512;
    float tmpL[512], tmpR[512];
    ma_uint32 remaining = frameCount, offset = 0;
    while (remaining > 0) {
        ma_uint32 n = remaining < CHUNK ? remaining : CHUNK;
        monk_synth_process(g_synth, tmpL, tmpR, n);
        for (ma_uint32 i = 0; i < n; i++) {
            out[(offset + i) * 2 + 0] = tmpL[i];
            out[(offset + i) * 2 + 1] = tmpR[i];
        }
        offset += n;
        remaining -= n;
    }
    // Update note active state for monk animation
    g_noteActive = (g_midiNoteCount > 0 || g_mouseDown);
    if (g_noteActive && g_synth)
        g_vowel = monk_synth_get_vowel(g_synth);
}

// ============================================================
// DLL Extractor (adapted from dll_extractor.cpp)
// ============================================================

static uint32_t crc32_table[256];
static bool crc32_ready = false;

static void init_crc32() {
    if (crc32_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) c = (c >> 1) ^ (c & 1 ? 0xEDB88320u : 0);
        crc32_table[i] = c;
    }
    crc32_ready = true;
}

static uint32_t compute_crc32(const uint8_t* data, size_t len) {
    init_crc32();
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < len; i++) crc = crc32_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFF;
}

enum class TranspMode { Opaque, KeyWhite, KeyTopLeft };
struct ResourceEntry { size_t fileOffset; const char* filename; int width, height, bpp; TranspMode transparency; };

static const size_t kExpectedDllSize = 3719168;
static const uint32_t kExpectedDllCrc = 0x9B0E96C2;

static const ResourceEntry kResources[] = {
    {0x00E1B0, "background.png", 360, 510, 8, TranspMode::Opaque},
    {0x03B310, "monk-strip.png", 1570, 1866, 8, TranspMode::Opaque},
    {0x3079A8, "fader-right-sm.png", 10, 10, 24, TranspMode::KeyWhite},
    {0x307B18, "fader-down-sm.png", 10, 10, 24, TranspMode::KeyWhite},
    {0x307C88, "fader-down-large.png", 20, 17, 24, TranspMode::KeyWhite},
    {0x3080B0, "knob-left.png", 50, 3000, 8, TranspMode::KeyTopLeft},
    {0x32E640, "knob-right.png", 50, 3000, 8, TranspMode::KeyTopLeft},
    {0x354BD0, "info.png", 253, 275, 24, TranspMode::Opaque},
};
static const int kNumResources = sizeof(kResources) / sizeof(kResources[0]);

static std::vector<uint8_t> dib_to_rgba(const uint8_t* dib, int width, int height, int bpp) {
    int headerSize = 40;
    int paletteEntries = 0;
    if (bpp <= 8) {
        int clrUsed = (int)(dib[32] | (dib[33] << 8) | (dib[34] << 16) | (dib[35] << 24));
        paletteEntries = (clrUsed != 0) ? clrUsed : (1 << bpp);
    }
    const uint8_t* palette = dib + headerSize;
    const uint8_t* pixels = palette + paletteEntries * 4;
    int rowBytes = ((width * bpp + 31) / 32) * 4;
    int rawH = (int)(dib[8] | (dib[9] << 8) | (dib[10] << 16) | (dib[11] << 24));
    bool bottomUp = (rawH > 0);
    std::vector<uint8_t> rgba(width * height * 4);
    for (int y = 0; y < height; y++) {
        int srcRow = bottomUp ? (height - 1 - y) : y;
        const uint8_t* row = pixels + srcRow * rowBytes;
        uint8_t* dst = rgba.data() + y * width * 4;
        for (int x = 0; x < width; x++) {
            uint8_t r, g, b;
            if (bpp == 24) { b = row[x*3]; g = row[x*3+1]; r = row[x*3+2]; }
            else if (bpp == 8) { uint8_t idx = row[x]; b = palette[idx*4]; g = palette[idx*4+1]; r = palette[idx*4+2]; }
            else { r = g = b = 128; }
            dst[x*4+0] = r; dst[x*4+1] = g; dst[x*4+2] = b; dst[x*4+3] = 255;
        }
    }
    return rgba;
}

static void apply_transparency(std::vector<uint8_t>& rgba, int w, int h, TranspMode mode) {
    if (mode == TranspMode::Opaque) return;
    uint8_t kr, kg, kb;
    if (mode == TranspMode::KeyWhite) { kr = kg = kb = 255; }
    else { kr = rgba[0]; kg = rgba[1]; kb = rgba[2]; }
    for (int i = 0; i < w * h; i++) {
        if (rgba[i*4] == kr && rgba[i*4+1] == kg && rgba[i*4+2] == kb) {
            rgba[i*4] = rgba[i*4+1] = rgba[i*4+2] = rgba[i*4+3] = 0;
        }
    }
}

static fs::path getConfigDir() {
    wchar_t* appData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appData))) {
        fs::path dir = fs::path(appData) / "MonkSynth";
        CoTaskMemFree(appData);
        return dir;
    }
    return fs::path(".");
}

static bool extractClassicTheme(const fs::path& dllPath) {
    FILE* f = _wfopen(dllPath.wstring().c_str(), L"rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    size_t fileSize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fileSize != kExpectedDllSize) { fclose(f); return false; }
    std::vector<uint8_t> dll(fileSize);
    if (fread(dll.data(), 1, fileSize, f) != fileSize) { fclose(f); return false; }
    fclose(f);
    uint32_t crc = compute_crc32(dll.data(), dll.size());
    if (crc != kExpectedDllCrc) return false;

    fs::path themeDir = getConfigDir() / "themes" / "classic";
    std::error_code ec;
    fs::create_directories(themeDir, ec);
    if (ec) return false;

    int extracted = 0;
    for (int i = 0; i < kNumResources; i++) {
        const auto& res = kResources[i];
        if (res.fileOffset + 40 > fileSize) continue;
        const uint8_t* dib = dll.data() + res.fileOffset;
        uint32_t biSize = dib[0] | (dib[1] << 8) | (dib[2] << 16) | (dib[3] << 24);
        if (biSize != 40) continue;
        auto rgba = dib_to_rgba(dib, res.width, res.height, res.bpp);
        if (rgba.empty()) continue;
        apply_transparency(rgba, res.width, res.height, res.transparency);
        fs::path outPath = themeDir / res.filename;
        if (stbi_write_png(outPath.u8string().c_str(), res.width, res.height, 4, rgba.data(), res.width * 4))
            extracted++;
    }

    // Write theme manifest
    fs::path manifest = themeDir / "theme.json";
    FILE* mf = _wfopen(manifest.wstring().c_str(), L"w");
    if (mf) { fprintf(mf, "{\n  \"name\": \"Classic Delay Lama\",\n  \"version\": \"1.0\"\n}\n"); fclose(mf); }

    return extracted > 0;
}

static bool hasClassicTheme() {
    fs::path dir = getConfigDir() / "themes" / "classic";
    return fs::is_regular_file(dir / "background.png") && fs::is_regular_file(dir / "monk-strip.png");
}

static void loadThemeImages() {
    fs::path dir = getConfigDir() / "themes" / "classic";
    auto load = [&](const wchar_t* name) -> Gdiplus::Bitmap* {
        fs::path p = dir / name;
        if (!fs::is_regular_file(p)) return nullptr;
        return new Gdiplus::Bitmap(p.wstring().c_str());
    };
    g_bgBitmap = load(L"background.png");
    g_monkStrip = load(L"monk-strip.png");
    g_knobLeft = load(L"knob-left.png");
    g_knobRight = load(L"knob-right.png");
    g_faderHandle = load(L"fader-down-large.png");
    g_faderSmDown = load(L"fader-down-sm.png");
    g_faderSmRight = load(L"fader-right-sm.png");
    g_hasTheme = (g_bgBitmap && g_monkStrip);
}

static bool promptAndExtract(HWND hwnd) {
    OPENFILENAMEW ofn = {};
    wchar_t file[MAX_PATH] = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd;
    ofn.lpstrFilter = L"Delay Lama DLL\0*.dll\0All Files\0*.*\0";
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Select the original Delay Lama DLL (Delay Lama.dll)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (!GetOpenFileNameW(&ofn)) return false;
    if (extractClassicTheme(fs::path(file))) {
        loadThemeImages();
        return g_hasTheme;
    }
    MessageBoxW(hwnd, L"Could not extract theme.\nMake sure you selected the original Delay Lama DLL\n(3.55 MB, from audionerdz.nl).",
                L"MonkSynth", MB_ICONWARNING);
    return false;
}

// --- Drawing (themed) ---

static void drawMonkFrame(Gdiplus::Graphics& g, int frameIndex) {
    if (!g_monkStrip) return;
    if (frameIndex < 0) frameIndex = 0;
    if (frameIndex >= STRIP_COLS * STRIP_ROWS) frameIndex = STRIP_COLS * STRIP_ROWS - 1;
    int col = frameIndex / STRIP_ROWS;
    int row = frameIndex % STRIP_ROWS;
    int srcX = col * STRIP_COL_W;
    int srcY = row * FRAME_H;
    g.DrawImage(g_monkStrip,
        Gdiplus::Rect(MONK_X, MONK_Y, MONK_W, MONK_H),
        srcX, srcY, FRAME_W, FRAME_H,
        Gdiplus::UnitPixel);
}

static void drawKnobFrame(Gdiplus::Graphics& g, Gdiplus::Bitmap* strip, int x, int y, float value) {
    if (!strip) return;
    int frame = (int)(value * 59.0f + 0.5f);
    if (frame < 0) frame = 0; if (frame > 59) frame = 59;
    int srcY = frame * KNOB_SZ;
    g.DrawImage(strip,
        Gdiplus::Rect(x, y, KNOB_SZ, KNOB_SZ),
        0, srcY, KNOB_SZ, KNOB_SZ,
        Gdiplus::UnitPixel);
}

static void drawFaderH(Gdiplus::Graphics& g, int x, int y, int w, int h, float value) {
    if (!g_faderHandle) return;
    int handleW = g_faderHandle->GetWidth();
    int handleH = g_faderHandle->GetHeight();
    int hx = x + (int)(value * (w - handleW));
    int hy = y + (h - handleH) / 2;
    g.DrawImage(g_faderHandle, hx, hy, handleW, handleH);
}

static void drawThemed(HDC hdc, int width, int height) {
    Gdiplus::Graphics g(hdc);
    g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);

    // Background
    if (g_bgBitmap)
        g.DrawImage(g_bgBitmap, 0, 0, WIN_W, WIN_H);

    // Monk animation
    if (g_noteActive) {
        int frameIndex = 6 + (int)(g_vowel * 23.0f + 0.5f);
        drawMonkFrame(g, frameIndex);
    } else {
        drawMonkFrame(g, g_idleFrame);
    }

    // XY pad cursor (subtle overlay on the flag area)
    if (g_mouseDown) {
        int cx = XY_X + (int)(g_xNorm * XY_W);
        int cy = XY_Y + (int)((1.0f - g_yNorm) * XY_H);
        Gdiplus::Pen pen(Gdiplus::Color(180, 255, 255, 255), 1.5f);
        g.DrawLine(&pen, cx - 8, cy, cx + 8, cy);
        g.DrawLine(&pen, cx, cy - 8, cx, cy + 8);
        Gdiplus::SolidBrush dot(Gdiplus::Color(200, 255, 220, 80));
        g.FillEllipse(&dot, cx - 4, cy - 4, 8, 8);
    }

    // Vowel fader (vertical, left of XY pad)
    if (g_faderSmRight) {
        int fy = 358 + (int)((1.0f - g_vowel) * 79);
        g.DrawImage(g_faderSmRight, 86, fy, 10, 10);
    }

    // Knobs
    drawKnobFrame(g, g_knobLeft, KNOB_L_X, KNOB_L_Y, g_portTime);
    drawKnobFrame(g, g_knobRight, KNOB_R_X, KNOB_R_Y, g_headSize);

    // Delay fader
    drawFaderH(g, DELAY_X, DELAY_Y, DELAY_W, DELAY_H, g_delayMix);
}

// --- Drawing (fallback, no theme) ---

static void drawFallback(HDC hdc, int width, int height) {
    Gdiplus::Graphics g(hdc);

    // Dark background
    Gdiplus::SolidBrush bg(Gdiplus::Color(255, 30, 30, 40));
    g.FillRectangle(&bg, 0, 0, width, height);

    // XY Pad area
    Gdiplus::SolidBrush padBg(Gdiplus::Color(255, 20, 20, 30));
    g.FillRectangle(&padBg, XY_X, XY_Y - 50, XY_W, XY_H + 50);
    Gdiplus::Pen border(Gdiplus::Color(255, 100, 100, 140), 2.0f);
    g.DrawRectangle(&border, XY_X, XY_Y - 50, XY_W, XY_H + 50);

    // Crosshair
    int cx = XY_X + (int)(g_xNorm * XY_W);
    int cy = (XY_Y - 50) + (int)((1.0f - g_yNorm) * (XY_H + 50));
    Gdiplus::Color crossColor = g_mouseDown ?
        Gdiplus::Color(255, 255, 180, 50) : Gdiplus::Color(255, 180, 180, 220);
    Gdiplus::Pen cross(crossColor, 2.0f);
    g.DrawLine(&cross, cx - 12, cy, cx + 12, cy);
    g.DrawLine(&cross, cx, cy - 12, cx, cy + 12);

    // Title and instructions
    Gdiplus::FontFamily family(L"Segoe UI");
    Gdiplus::Font titleFont(&family, 18, Gdiplus::FontStyleBold);
    Gdiplus::Font helpFont(&family, 10, Gdiplus::FontStyleRegular);
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 220, 220, 255));
    Gdiplus::SolidBrush gray(Gdiplus::Color(255, 130, 130, 170));

    g.DrawString(L"MonkSynth Standalone", -1, &titleFont, Gdiplus::PointF(20, 10), &white);
    g.DrawString(L"No theme loaded. Right-click to import Delay Lama DLL.", -1, &helpFont, Gdiplus::PointF(20, 40), &gray);
    g.DrawString(L"Piano:  Z X C V B N M  /  Q W E R T Y U I", -1, &helpFont, Gdiplus::PointF(20, (float)height - 60), &gray);
    g.DrawString(L"Black:  S D  G H J  /  2 3  5 6 7", -1, &helpFont, Gdiplus::PointF(20, (float)height - 42), &gray);
    g.DrawString(L"Click & drag XY pad  |  Esc to quit", -1, &helpFont, Gdiplus::PointF(20, (float)height - 24), &gray);
}

// --- Hit testing ---

static bool hitRect(int mx, int my, int x, int y, int w, int h) {
    return mx >= x && mx < x + w && my >= y && my < y + h;
}

// --- Idle animation timer ---

static void CALLBACK idleTimerProc(HWND hwnd, UINT, UINT_PTR, DWORD) {
    if (g_noteActive) return;
    int prev = g_idleFrame;
    g_idleTick++;
    switch (g_idlePhase) {
    case kHold:
        if ((g_idleTick >= 14 && g_idleTick < 17) || (g_idleTick >= 31 && g_idleTick < 34))
            g_idleFrame = 2;
        else
            g_idleFrame = 5;
        if (g_idleTick >= 48) {
            g_idlePhase = kShuffle;
            g_idleTick = 0;
            g_shufflePos = 0;
            g_idleFrame = kShuffleSeq[0];
        }
        break;
    case kShuffle:
        if (g_idleTick % 2 == 0) {
            g_shufflePos = (g_shufflePos + 1) % 24;
            g_idleFrame = kShuffleSeq[g_shufflePos];
        }
        if (g_shufflePos == 0 && g_idleTick > 2) {
            g_idlePhase = kHold;
            g_idleTick = 0;
            g_idleFrame = 5;
        }
        break;
    }
    if (g_idleFrame != prev || g_noteActive)
        InvalidateRect(hwnd, NULL, FALSE);
}

// --- Window procedure ---

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE:
        SetTimer(hwnd, 1, 100, idleTimerProc);
        SetTimer(hwnd, 2, 33, [](HWND h, UINT, UINT_PTR, DWORD) {
            if (g_noteActive || g_mouseDown) InvalidateRect(h, NULL, FALSE);
        });
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT cr; GetClientRect(hwnd, &cr);
        HDC memDC = CreateCompatibleDC(hdc);
        HBITMAP memBM = CreateCompatibleBitmap(hdc, cr.right, cr.bottom);
        HBITMAP oldBM = (HBITMAP)SelectObject(memDC, memBM);
        if (g_hasTheme)
            drawThemed(memDC, cr.right, cr.bottom);
        else
            drawFallback(memDC, cr.right, cr.bottom);
        BitBlt(hdc, 0, 0, cr.right, cr.bottom, memDC, 0, 0, SRCCOPY);
        SelectObject(memDC, oldBM);
        DeleteObject(memBM);
        DeleteDC(memDC);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_RBUTTONUP:
        if (!g_hasTheme) {
            promptAndExtract(hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        SetCapture(hwnd);
        int mx = LOWORD(lParam), my = HIWORD(lParam);

        if (hitRect(mx, my, XY_X, g_hasTheme ? XY_Y : XY_Y - 50, XY_W, g_hasTheme ? XY_H : XY_H + 50)) {
            g_dragTarget = kDragXYPad;
            g_mouseDown = true;
            int padTop = g_hasTheme ? XY_Y : (XY_Y - 50);
            int padH = g_hasTheme ? XY_H : (XY_H + 50);
            g_xNorm = (float)(mx - XY_X) / XY_W;
            g_yNorm = 1.0f - (float)(my - padTop) / padH;
            if (g_xNorm < 0) g_xNorm = 0; if (g_xNorm > 1) g_xNorm = 1;
            if (g_yNorm < 0) g_yNorm = 0; if (g_yNorm > 1) g_yNorm = 1;
            if (g_synth) {
                monk_synth_set_vowel(g_synth, g_yNorm);
                monk_synth_set_pitch_hz(g_synth, 130.81f * powf(2.0f, g_xNorm));
                monk_synth_note_on(g_synth, 60, 1.0f);
            }
        } else if (g_hasTheme && hitRect(mx, my, KNOB_L_X, KNOB_L_Y, KNOB_SZ, KNOB_SZ)) {
            g_dragTarget = kDragKnobLeft;
            g_dragStartY = my;
            g_dragStartVal = g_portTime;
        } else if (g_hasTheme && hitRect(mx, my, KNOB_R_X, KNOB_R_Y, KNOB_SZ, KNOB_SZ)) {
            g_dragTarget = kDragKnobRight;
            g_dragStartY = my;
            g_dragStartVal = g_headSize;
        } else if (g_hasTheme && hitRect(mx, my, DELAY_X, DELAY_Y, DELAY_W, DELAY_H)) {
            g_dragTarget = kDragDelay;
            g_delayMix = (float)(mx - DELAY_X) / DELAY_W;
            if (g_delayMix < 0) g_delayMix = 0; if (g_delayMix > 1) g_delayMix = 1;
            if (g_synth) monk_synth_set_delay_mix(g_synth, g_delayMix);
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_MOUSEMOVE: {
        int mx = LOWORD(lParam), my = HIWORD(lParam);
        switch (g_dragTarget) {
        case kDragXYPad: {
            int padTop = g_hasTheme ? XY_Y : (XY_Y - 50);
            int padH = g_hasTheme ? XY_H : (XY_H + 50);
            g_xNorm = (float)(mx - XY_X) / XY_W;
            g_yNorm = 1.0f - (float)(my - padTop) / padH;
            if (g_xNorm < 0) g_xNorm = 0; if (g_xNorm > 1) g_xNorm = 1;
            if (g_yNorm < 0) g_yNorm = 0; if (g_yNorm > 1) g_yNorm = 1;
            if (g_synth) {
                monk_synth_set_vowel(g_synth, g_yNorm);
                monk_synth_set_pitch_hz(g_synth, 130.81f * powf(2.0f, g_xNorm));
            }
            break;
        }
        case kDragKnobLeft: {
            float delta = (float)(g_dragStartY - my) / 150.0f;
            g_portTime = g_dragStartVal + delta;
            if (g_portTime < 0) g_portTime = 0; if (g_portTime > 1) g_portTime = 1;
            if (g_synth) monk_synth_set_glide(g_synth, g_portTime);
            break;
        }
        case kDragKnobRight: {
            float delta = (float)(g_dragStartY - my) / 150.0f;
            g_headSize = g_dragStartVal + delta;
            if (g_headSize < 0) g_headSize = 0; if (g_headSize > 1) g_headSize = 1;
            if (g_synth) monk_synth_set_voice(g_synth, g_headSize);
            break;
        }
        case kDragDelay: {
            g_delayMix = (float)(mx - DELAY_X) / DELAY_W;
            if (g_delayMix < 0) g_delayMix = 0; if (g_delayMix > 1) g_delayMix = 1;
            if (g_synth) monk_synth_set_delay_mix(g_synth, g_delayMix);
            break;
        }
        default: break;
        }
        if (g_dragTarget != kDragNone)
            InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_LBUTTONUP: {
        ReleaseCapture();
        if (g_dragTarget == kDragXYPad) {
            g_mouseDown = false;
            if (g_synth && g_midiNoteCount == 0)
                monk_synth_note_off(g_synth, 60);
        }
        g_dragTarget = kDragNone;
        // Reset idle animation on note off
        if (!g_noteActive) {
            g_idlePhase = kHold;
            g_idleTick = 0;
            g_idleFrame = 5;
        }
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    }

    case WM_KEYDOWN: {
        if (wParam == VK_ESCAPE) { PostQuitMessage(0); return 0; }
        int note = vkeyToMidi(wParam);
        if (note >= 0 && !g_keyHeld[note]) {
            g_keyHeld[note] = true;
            g_midiNoteCount++;
            if (g_synth) monk_synth_note_on(g_synth, (uint8_t)note, 0.8f);
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_KEYUP: {
        int note = vkeyToMidi(wParam);
        if (note >= 0 && g_keyHeld[note]) {
            g_keyHeld[note] = false;
            if (g_midiNoteCount > 0) g_midiNoteCount--;
            if (g_synth) monk_synth_note_off(g_synth, (uint8_t)note);
            if (!g_noteActive && !g_mouseDown) {
                g_idlePhase = kHold;
                g_idleTick = 0;
                g_idleFrame = 5;
            }
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;
    }

    case WM_DESTROY:
        KillTimer(hwnd, 1);
        KillTimer(hwnd, 2);
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

// --- Entry point ---

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    // Init GDI+
    Gdiplus::GdiplusStartupInput gdipInput;
    Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdipInput, NULL);

    // Init synth
    const float SAMPLE_RATE = 48000.0f;
    g_synth = monk_synth_new(SAMPLE_RATE);
    if (!g_synth) {
        MessageBoxW(NULL, L"Failed to create synth engine", L"MonkSynth", MB_ICONERROR);
        return 1;
    }
    monk_synth_set_vowel(g_synth, 0.5f);
    monk_synth_set_glide(g_synth, 0.5f);
    monk_synth_set_delay_mix(g_synth, 0.3f);
    monk_synth_set_delay_rate(g_synth, 0.5f);
    monk_synth_set_voice(g_synth, 0.5f);
    monk_synth_set_vibrato(g_synth, 0.0f);
    monk_synth_set_volume(g_synth, 0.8f);
    monk_synth_set_level(g_synth, 1.0f);
    monk_synth_set_attack(g_synth, 0.0f);
    monk_synth_set_decay(g_synth, 0.0f);
    monk_synth_set_sustain(g_synth, 1.0f);
    monk_synth_set_release(g_synth, 0.1f);

    // Load theme if available
    if (hasClassicTheme())
        loadThemeImages();

    // Init audio
    ma_device_config config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 2;
    config.sampleRate = (ma_uint32)SAMPLE_RATE;
    config.dataCallback = audioCallback;
    config.periodSizeInFrames = 256;

    if (ma_device_init(NULL, &config, &g_device) != MA_SUCCESS) {
        MessageBoxW(NULL, L"Failed to initialize audio device", L"MonkSynth", MB_ICONERROR);
        monk_synth_free(g_synth);
        return 1;
    }
    ma_device_start(&g_device);

    // Create window
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = L"MonkSynthStandalone";
    wc.hIcon = LoadIcon(NULL, IDI_APPLICATION);
    RegisterClassExW(&wc);

    RECT wr = { 0, 0, WIN_W, WIN_H };
    DWORD style = (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX));
    AdjustWindowRect(&wr, style, FALSE);

    HWND hwnd = CreateWindowExW(0, L"MonkSynthStandalone", L"MonkSynth",
        style | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        NULL, NULL, hInstance, NULL);

    if (!hwnd) {
        ma_device_uninit(&g_device);
        monk_synth_free(g_synth);
        return 1;
    }

    // If no theme, prompt immediately
    if (!g_hasTheme) {
        int result = MessageBoxW(hwnd,
            L"MonkSynth needs the original Delay Lama DLL to display the classic theme.\n\n"
            L"The DLL is free from audionerdz.nl/download.htm\n\n"
            L"Would you like to select the DLL now?",
            L"MonkSynth - Import Theme", MB_YESNO | MB_ICONQUESTION);
        if (result == IDYES) {
            promptAndExtract(hwnd);
            InvalidateRect(hwnd, NULL, FALSE);
        }
    }

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Cleanup
    ma_device_uninit(&g_device);
    monk_synth_free(g_synth);
    delete g_bgBitmap; delete g_monkStrip; delete g_knobLeft; delete g_knobRight;
    delete g_faderHandle; delete g_faderSmDown; delete g_faderSmRight;
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    CoUninitialize();

    return (int)msg.wParam;
}
