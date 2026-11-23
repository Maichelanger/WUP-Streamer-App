// wupscreen: stream the Windows desktop to the Wii U GamePad and use the GamePad as a controller.
//   video  : DXGI Desktop Duplication -> letterboxed 854x480 -> wupstream_frame
//   buttons: virtual Xbox 360 pad (ViGEm); the X360 rumble goes to the pad's motor
//   sound  : WASAPI loopback of what the PC plays (default output device), 48 kHz stereo to the pad
//   motion : CemuhookUDP (DSU) server on 127.0.0.1:26760 (gyro, accel, touch, and the buttons too)
// Build: sh build.sh (MSYS2 UCRT64 shell, repo root) -> build/host/wupscreen.exe
// Settings: wupscreen.ini next to the program (written with defaults on the first run).
// Touch mouse: the pad's TV button switches it on and off (or start with --mouse)
// Options: --motion-debug          print raw accel/gyro about 4 times a second
//          --gyro-cal DEGREES      hold ZR while turning the pad exactly DEGREES about one axis, release: prints the gyro scale
// Quit: HOME+MINUS on the pad, or Ctrl+C.
#include <winsock2.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmreg.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <string>
#include <mutex>
#include <thread>
#include <vector>
#include <ViGEm/Client.h>
#include "wupstream.h"

using Microsoft::WRL::ComPtr;

static const int W = WUPSTREAM_W, H = WUPSTREAM_H;
static std::mutex g_mu;
static std::vector<uint32_t> g_latest(W * H, 0xff000000u);   // BGRA, letterboxed
static std::atomic<bool> g_quit{false};
static wupstream *g_pad = nullptr;

static double now_s() { LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (double)c.QuadPart / (double)f.QuadPart; }

// ---------------------------------------------------------------- video
// Where the desktop sits inside the pad's 854x480 picture (letterboxed), and which monitor rectangle it is: the touch
// screen needs this to turn a touch into a point on the desktop.
struct Geo { int sw = 0, sh = 0, ox = 0, oy = 0, dw = 0, dh = 0; RECT mon = { 0, 0, 0, 0 }; bool valid = false; };
static std::mutex g_geo_mu;
static Geo g_geo;
static double CURSOR_BOOST = 1.6;                            // the cursor is drawn this much larger than the picture's scale (config: cursor_size)
static int g_monitor = 0;                                    // which output of the graphics card to stream (config: monitor)

static Geo make_geo(int sw, int sh) {
    Geo g; g.sw = sw; g.sh = sh;
    double s = (double)W / sw < (double)H / sh ? (double)W / sw : (double)H / sh;
    g.dw = std::min(W, (int)(sw * s)); g.dh = std::min(H, (int)(sh * s));
    g.ox = (W - g.dw) / 2; g.oy = (H - g.dh) / 2;
    return g;
}
// Scale a BGRA source into the letterboxed 854x480 buffer (2x2 taps per output pixel).
static void scale_letterbox(const uint8_t *src, int pitch, const Geo &g, uint32_t *dst) {
    int sw = g.sw, sh = g.sh, dw = g.dw, dh = g.dh;
    std::vector<int> xa(dw), xb(dw);
    for (int x = 0; x < dw; x++) {
        xa[x] = (int)((x + 0.25) * sw / dw); xb[x] = (int)((x + 0.75) * sw / dw);
        if (xb[x] >= sw) xb[x] = sw - 1;
    }
    for (int y = 0; y < dh; y++) {
        int ya = (int)((y + 0.25) * sh / dh), yb = (int)((y + 0.75) * sh / dh);
        if (yb >= sh) yb = sh - 1;
        const uint8_t *ra = src + (size_t)ya * pitch, *rb = src + (size_t)yb * pitch;
        uint32_t *o = dst + (size_t)(g.oy + y) * W + g.ox;
        for (int x = 0; x < dw; x++) {
            const uint8_t *p0 = ra + xa[x] * 4, *p1 = ra + xb[x] * 4, *p2 = rb + xa[x] * 4, *p3 = rb + xb[x] * 4;
            uint32_t b = (p0[0] + p1[0] + p2[0] + p3[0]) >> 2, gg = (p0[1] + p1[1] + p2[1] + p3[1]) >> 2, r = (p0[2] + p1[2] + p2[2] + p3[2]) >> 2;
            o[x] = 0xff000000u | r << 16 | gg << 8 | b;          // BGRA in memory = 0xAARRGGBB little-endian
        }
    }
}

// Desktop Duplication frames have no mouse cursor: the pointer's shape and position come separately, so it is drawn here.
// A sprite pixel is: mode 0 transparent, 1 blended (alpha in the top byte), 2 XORed onto the picture.
struct Sprite { int w = 0, h = 0, hx = 0, hy = 0; std::vector<uint32_t> px; std::vector<uint8_t> mode; };
static bool build_sprite(const DXGI_OUTDUPL_POINTER_SHAPE_INFO &si, const uint8_t *buf, Sprite &sp) {
    sp.w = (int)si.Width; sp.hx = si.HotSpot.x; sp.hy = si.HotSpot.y;
    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        sp.h = (int)si.Height / 2;                           // an AND mask, then an XOR mask, 1 bit per pixel
        sp.px.assign((size_t)sp.w * sp.h, 0); sp.mode.assign((size_t)sp.w * sp.h, 0);
        for (int y = 0; y < sp.h; y++)
            for (int x = 0; x < sp.w; x++) {
                int bit = 0x80 >> (x & 7);
                bool an = buf[(size_t)y * si.Pitch + x / 8] & bit, xo = buf[(size_t)(y + sp.h) * si.Pitch + x / 8] & bit;
                size_t i = (size_t)y * sp.w + x;
                if (!an) { sp.px[i] = xo ? 0xffffffffu : 0xff000000u; sp.mode[i] = 1; }
                else if (xo) { sp.px[i] = 0x00ffffffu; sp.mode[i] = 2; }
            }
        return true;
    }
    if (si.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR && si.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) return false;
    sp.h = (int)si.Height;
    sp.px.assign((size_t)sp.w * sp.h, 0); sp.mode.assign((size_t)sp.w * sp.h, 0);
    for (int y = 0; y < sp.h; y++)
        for (int x = 0; x < sp.w; x++) {
            uint32_t v; memcpy(&v, buf + (size_t)y * si.Pitch + (size_t)x * 4, 4);
            size_t i = (size_t)y * sp.w + x;
            if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) { sp.px[i] = v; sp.mode[i] = 1; }
            else if ((v >> 24) == 0) { sp.px[i] = v | 0xff000000u; sp.mode[i] = 1; }     // masked colour: alpha 0 = replace
            else { sp.px[i] = v & 0x00ffffffu; sp.mode[i] = 2; }                          //                alpha FF = XOR
        }
    return true;
}
// px, py: the pointer's top-left on the output, in desktop pixels. The hot spot stays where it is when the cursor is enlarged.
static void draw_cursor(uint32_t *dst, const Sprite &sp, const Geo &g, int px, int py) {
    double s = (double)g.dw / g.sw, sc = s * CURSOR_BOOST;
    double hx = g.ox + (px + sp.hx) * s, hy = g.oy + (py + sp.hy) * s;
    double left = hx - sp.hx * sc, top = hy - sp.hy * sc;
    int x0 = std::max(0, (int)std::floor(left)), x1 = std::min(W, (int)std::ceil(left + sp.w * sc));
    int y0 = std::max(0, (int)std::floor(top)), y1 = std::min(H, (int)std::ceil(top + sp.h * sc));
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) {
            int sx = (int)((x + 0.5 - left) / sc), sy = (int)((y + 0.5 - top) / sc);
            if (sx < 0 || sy < 0 || sx >= sp.w || sy >= sp.h) continue;
            size_t i = (size_t)sy * sp.w + sx;
            uint32_t &d = dst[(size_t)y * W + x], c = sp.px[i];
            if (sp.mode[i] == 2) d ^= c & 0x00ffffffu;
            else if (sp.mode[i] == 1) {
                uint32_t a = c >> 24, r = 0;
                for (int sh = 0; sh <= 16; sh += 8) r |= (((c >> sh & 255) * a + (d >> sh & 255) * (255 - a)) / 255) << sh;
                d = 0xff000000u | r;
            }
        }
}

static void capture_thread() {
    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        fprintf(stderr, "D3D11CreateDevice failed\n"); g_quit = true; return;
    }
    ComPtr<IDXGIDevice> dxdev; dev.As(&dxdev);
    ComPtr<IDXGIAdapter> adapter; dxdev->GetAdapter(&adapter);
    ComPtr<IDXGIOutput> out; ComPtr<IDXGIOutput1> out1;
    if (FAILED(adapter->EnumOutputs((UINT)g_monitor, &out)) || FAILED(out.As(&out1))) {
        fprintf(stderr, "no output %d on the GPU's adapter (wrong monitor number, or a laptop with a hybrid GPU?)\n", g_monitor); g_quit = true; return;
    }
    ComPtr<IDXGIOutputDuplication> dupl;
    ComPtr<ID3D11Texture2D> staging;
    std::vector<uint32_t> base(W * H, 0xff000000u), tmp(W * H);   // base: the desktop alone; tmp: with the cursor on it
    Sprite spr; bool ptr_visible = false; int ptr_x = 0, ptr_y = 0;
    Geo geo;
    while (!g_quit) {
        if (!dupl) {
            staging.Reset();
            HRESULT hr = out1->DuplicateOutput(dev.Get(), &dupl);
            if (FAILED(hr)) { fprintf(stderr, "DuplicateOutput failed (0x%08lx), retrying\n", (unsigned long)hr); Sleep(500); continue; }
            DXGI_OUTPUT_DESC od; out->GetDesc(&od); geo.mon = od.DesktopCoordinates;
        }
        DXGI_OUTDUPL_FRAME_INFO fi; ComPtr<IDXGIResource> res;
        HRESULT hr = dupl->AcquireNextFrame(16, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;             // nothing new: the library repeats the last picture
        if (FAILED(hr)) { dupl.Reset(); continue; }              // access lost (mode change, UAC, ...): reopen
        bool desk = fi.LastPresentTime.QuadPart != 0, ptr = fi.LastMouseUpdateTime.QuadPart != 0;
        if (ptr) {
            ptr_visible = fi.PointerPosition.Visible != 0; ptr_x = fi.PointerPosition.Position.x; ptr_y = fi.PointerPosition.Position.y;
            if (fi.PointerShapeBufferSize) {
                std::vector<uint8_t> sb(fi.PointerShapeBufferSize); UINT need = 0; DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
                if (SUCCEEDED(dupl->GetFramePointerShape((UINT)sb.size(), sb.data(), &need, &si))) build_sprite(si, sb.data(), spr);
            }
        }
        D3D11_TEXTURE2D_DESC d = {};
        if (desk) {
            ComPtr<ID3D11Texture2D> tex; res.As(&tex);
            tex->GetDesc(&d);
            if (!staging) {
                D3D11_TEXTURE2D_DESC sd = d;
                sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
                if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) { dupl->ReleaseFrame(); g_quit = true; return; }
                RECT mon = geo.mon; geo = make_geo((int)d.Width, (int)d.Height); geo.mon = mon; geo.valid = true;
                { std::lock_guard<std::mutex> lk(g_geo_mu); g_geo = geo; }
                std::fill(base.begin(), base.end(), 0xff000000u);   // fresh black bars
            }
            ctx->CopyResource(staging.Get(), tex.Get());
        }
        dupl->ReleaseFrame();
        if (desk) {
            D3D11_MAPPED_SUBRESOURCE m;
            if (FAILED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) continue;
            scale_letterbox((const uint8_t *)m.pData, (int)m.RowPitch, geo, base.data());
            ctx->Unmap(staging.Get(), 0);
        }
        if ((desk || ptr) && staging) {
            tmp = base;
            if (ptr_visible && spr.w > 0) draw_cursor(tmp.data(), spr, geo, ptr_x, ptr_y);
            std::lock_guard<std::mutex> lk(g_mu);
            g_latest = tmp;
        }
    }
}

// ---------------------------------------------------------------- GamePad -> virtual Xbox 360 pad
static bool POSITIONAL_ABXY = true;   // true: Wii U A/B/X/Y -> Xbox B/A/Y/X (same physical spot); false: same letters
static const double STICK_MAX = 1100.0;     // raw full tilt
static double DEADZONE = 0.08;              // fraction of full tilt, radial

static void stick(int rx, int ry, SHORT &ox, SHORT &oy) {
    double x = rx / STICK_MAX, y = ry / STICK_MAX, m = std::sqrt(x * x + y * y);
    if (m < DEADZONE) { ox = oy = 0; return; }
    double k = (std::min(m, 1.0) - DEADZONE) / (1.0 - DEADZONE) / m;      // output starts at 0 past the deadzone
    ox = (SHORT)std::lround(std::max(-1.0, std::min(1.0, x * k)) * 32767);
    oy = (SHORT)std::lround(std::max(-1.0, std::min(1.0, y * k)) * 32767);
}
static XUSB_REPORT make_report(const wupstream_input_t &in) {
    XUSB_REPORT r{};
    uint32_t b = in.buttons;
    auto on = [&](uint32_t m, USHORT x) { if (b & m) r.wButtons |= x; };
    on(WUPSTREAM_UP, XUSB_GAMEPAD_DPAD_UP); on(WUPSTREAM_DOWN, XUSB_GAMEPAD_DPAD_DOWN);
    on(WUPSTREAM_LEFT, XUSB_GAMEPAD_DPAD_LEFT); on(WUPSTREAM_RIGHT, XUSB_GAMEPAD_DPAD_RIGHT);
    on(WUPSTREAM_PLUS, XUSB_GAMEPAD_START); on(WUPSTREAM_MINUS, XUSB_GAMEPAD_BACK);
    on(WUPSTREAM_L, XUSB_GAMEPAD_LEFT_SHOULDER); on(WUPSTREAM_R, XUSB_GAMEPAD_RIGHT_SHOULDER);
    on(WUPSTREAM_L3, XUSB_GAMEPAD_LEFT_THUMB); on(WUPSTREAM_R3, XUSB_GAMEPAD_RIGHT_THUMB);
    on(WUPSTREAM_HOME, XUSB_GAMEPAD_GUIDE);
    if (POSITIONAL_ABXY) {
        on(WUPSTREAM_A, XUSB_GAMEPAD_B); on(WUPSTREAM_B, XUSB_GAMEPAD_A);
        on(WUPSTREAM_X, XUSB_GAMEPAD_Y); on(WUPSTREAM_Y, XUSB_GAMEPAD_X);
    } else {
        on(WUPSTREAM_A, XUSB_GAMEPAD_A); on(WUPSTREAM_B, XUSB_GAMEPAD_B);
        on(WUPSTREAM_X, XUSB_GAMEPAD_X); on(WUPSTREAM_Y, XUSB_GAMEPAD_Y);
    }
    r.bLeftTrigger = (b & WUPSTREAM_ZL) ? 255 : 0;     // ZL/ZR are digital on the GamePad
    r.bRightTrigger = (b & WUPSTREAM_ZR) ? 255 : 0;
    stick(in.lx, in.ly, r.sThumbLX, r.sThumbLY);
    stick(in.rx, in.ry, r.sThumbRX, r.sThumbRY);
    return r;
}
// The game's rumble (large or small motor) -> the pad's single on/off motor.
static VOID CALLBACK on_rumble(PVIGEM_CLIENT, PVIGEM_TARGET, UCHAR large, UCHAR small, UCHAR, LPVOID) {
    if (g_pad) wupstream_rumble(g_pad, large || small);
}

// ---------------------------------------------------------------- motion: CemuhookUDP (DSU) server
// Raw pad units -> DSU units. These need calibrating on a real pad (see --gyro-cal and --motion-debug).
static const double ACCEL_PER_G = 7920.0;                   // measured: |accel| at rest on this pad (the library header says about 8200)
static const double GYRO_DPS_PER_UNIT = 0.0081;             // measured with --gyro-cal on 3 axes: 0.00854, 0.00750, 0.00829 (mean 0.0081)
// DSU's frame (DS4-like, as emulators expect it): x to the controller's right, y toward its top edge, z out of the face.
// DSU accel is the gravity vector in those axes (flat on a table face up: z = -1); DSU gyro is pitch (-gx), yaw (+gy), roll (-gz)
// of a right-handed rate about the same axes. The GamePad's own frame, measured with the orientation test (held normally,
// landscape): its x axis points down the screen, y points to the screen's left, z goes into the screen. So:
//   DSU accel x = pad y,  y = pad x,  z = pad z
//   DSU gyro pitch = +pad gy,  yaw = +pad gx (tested: the textbook -gx came out inverted in Lichii),  roll = +pad gz
static const int    ACCEL_SRC[3]  = { 1, 0, 2 };
static const double ACCEL_SIGN[3] = { 1, 1, 1 };
static const int    GYRO_SRC[3]   = { 1, 0, 2 };
static const double GYRO_SIGN[3]  = { 1, 1, 1 };            // yaw flipped after testing in Lichii (left/right was inverted)
static double g_gyro_bias[3] = { 0, 0, 0 };                // pad-axis zero-rate offsets, learned while the pad lies still
static const int    DSU_PORT = 26760;
static const double TOUCH_W = 1920, TOUCH_H = 942;          // the touchpad size DSU clients assume

static uint32_t crc32(const uint8_t *p, size_t n) {
    static uint32_t t[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; i++) { uint32_t c = i; for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1; t[i] = c; } init = true; }
    uint32_t c = 0xffffffffu;
    while (n--) c = t[(c ^ *p++) & 0xff] ^ (c >> 8);
    return ~c;
}

struct Sub { sockaddr_in addr; double last; };
static SOCKET g_dsu = INVALID_SOCKET;
static std::mutex g_dsu_mu;
static std::vector<Sub> g_subs;
static std::atomic<uint32_t> g_dsu_pkt{0};
static std::atomic<int> g_battery{0xEF};                    // DSU battery byte, updated with every input
static const uint32_t DSU_ID = 0x57555031;

// header (16) + event type (4) + payload; the length field covers the type and payload; the CRC is over all of it with the CRC zeroed
static std::vector<uint8_t> dsu_packet(uint32_t type, const uint8_t *payload, size_t n) {
    std::vector<uint8_t> p(20 + n, 0);
    memcpy(p.data(), "DSUS", 4);
    uint16_t ver = 1001, len = (uint16_t)(4 + n);
    memcpy(&p[4], &ver, 2); memcpy(&p[6], &len, 2); memcpy(&p[12], &DSU_ID, 4); memcpy(&p[16], &type, 4);
    if (n) memcpy(&p[20], payload, n);
    uint32_t c = crc32(p.data(), p.size()); memcpy(&p[8], &c, 4);
    return p;
}
static void dsu_reply(const sockaddr_in &to, const std::vector<uint8_t> &p) {
    sendto(g_dsu, (const char *)p.data(), (int)p.size(), 0, (const sockaddr *)&to, sizeof to);
}
static void shared_info(uint8_t *o, int slot) {             // 11 bytes: slot, state, model, connection, MAC, battery
    bool up = slot == 0;
    o[0] = (uint8_t)slot; o[1] = up ? 2 : 0; o[2] = up ? 2 : 0; o[3] = up ? 2 : 0;   // connected, full gyro, bluetooth
    static const uint8_t mac[6] = { 0x57, 0x55, 0x50, 0x00, 0x00, 0x01 };
    if (up) memcpy(o + 4, mac, 6); else memset(o + 4, 0, 6);
    o[10] = up ? (uint8_t)g_battery.load() : 0;
}
static void dsu_server() {
    uint8_t b[256];
    while (!g_quit) {
        sockaddr_in from; int fl = sizeof from;
        int n = recvfrom(g_dsu, (char *)b, sizeof b, 0, (sockaddr *)&from, &fl);
        if (n < 20 || memcmp(b, "DSUC", 4)) continue;
        uint32_t type; memcpy(&type, b + 16, 4);
        if (type == 0x100000) {                             // protocol version
            uint16_t v = 1001; dsu_reply(from, dsu_packet(type, (uint8_t *)&v, 2));
        } else if (type == 0x100001 && n >= 24) {           // which pads exist
            int32_t cnt; memcpy(&cnt, b + 20, 4);
            for (int i = 0; i < cnt && i < 4 && 24 + i < n; i++) {
                uint8_t o[12] = { 0 }; shared_info(o, b[24 + i]);
                dsu_reply(from, dsu_packet(type, o, 12));
            }
        } else if (type == 0x100002) {                      // subscribe to pad data (repeated by the client about every second)
            std::lock_guard<std::mutex> lk(g_dsu_mu);
            double t = now_s(); bool found = false;
            for (auto &s : g_subs) if (s.addr.sin_addr.s_addr == from.sin_addr.s_addr && s.addr.sin_port == from.sin_port) { s.last = t; found = true; }
            if (!found) g_subs.push_back({ from, t });
        }
    }
}
static void dsu_publish(const wupstream_input_t &in) {
    std::lock_guard<std::mutex> lk(g_dsu_mu);
    double t = now_s();
    g_subs.erase(std::remove_if(g_subs.begin(), g_subs.end(), [&](const Sub &s) { return t - s.last > 5; }), g_subs.end());
    g_battery = in.battery < 0 ? 0 : in.charging ? 0xEE : in.battery < 10 ? 1 : in.battery < 30 ? 2 : in.battery < 60 ? 3 : in.battery < 90 ? 4 : 5;
    if (g_subs.empty()) return;
    uint8_t d[80] = { 0 };
    shared_info(d, 0);
    d[11] = 1;                                              // connected
    uint32_t pk = g_dsu_pkt++; memcpy(d + 12, &pk, 4);
    uint32_t b = in.buttons;
    auto has = [&](uint32_t m) { return (b & m) != 0; };
    uint8_t b1 = 0, b2 = 0;                                 // b1: share L3 R3 options up right down left; b2: Y B A X R1 L1 R2 L2
    const bool f1[8] = { has(WUPSTREAM_MINUS), has(WUPSTREAM_L3), has(WUPSTREAM_R3), has(WUPSTREAM_PLUS),
                         has(WUPSTREAM_UP), has(WUPSTREAM_RIGHT), has(WUPSTREAM_DOWN), has(WUPSTREAM_LEFT) };
    for (int i = 0; i < 8; i++) if (f1[i]) b1 |= (uint8_t)(1 << i);
    bool fa = has(WUPSTREAM_A), fb = has(WUPSTREAM_B), fx = has(WUPSTREAM_X), fy = has(WUPSTREAM_Y);
    bool tri, cir, cro, squ;                                // DS4 names: triangle top, circle right, cross bottom, square left
    if (POSITIONAL_ABXY) { tri = fx; cir = fa; cro = fb; squ = fy; } else { tri = fy; cir = fb; cro = fa; squ = fx; }
    const bool f2[8] = { tri, cir, cro, squ, has(WUPSTREAM_R), has(WUPSTREAM_L), has(WUPSTREAM_ZR), has(WUPSTREAM_ZL) };
    for (int i = 0; i < 8; i++) if (f2[i]) b2 |= (uint8_t)(1 << i);
    d[16] = b1; d[17] = b2; d[18] = has(WUPSTREAM_HOME) ? 1 : 0; d[19] = in.touched ? 1 : 0;
    auto ax = [](int v) { return (uint8_t)(128 + std::max(-1.0, std::min(1.0, v / STICK_MAX)) * 127); };   // 255 = up/right
    d[20] = ax(in.lx); d[21] = ax(in.ly); d[22] = ax(in.rx); d[23] = ax(in.ry);
    d[24] = has(WUPSTREAM_LEFT) ? 255 : 0; d[25] = has(WUPSTREAM_DOWN) ? 255 : 0; d[26] = has(WUPSTREAM_RIGHT) ? 255 : 0; d[27] = has(WUPSTREAM_UP) ? 255 : 0;
    d[28] = tri ? 255 : 0; d[29] = cir ? 255 : 0; d[30] = cro ? 255 : 0; d[31] = squ ? 255 : 0;
    d[32] = has(WUPSTREAM_R) ? 255 : 0; d[33] = has(WUPSTREAM_L) ? 255 : 0; d[34] = has(WUPSTREAM_ZR) ? 255 : 0; d[35] = has(WUPSTREAM_ZL) ? 255 : 0;
    static uint8_t touch_id = 0; static bool was_touched = false;
    if (in.touched && !was_touched) touch_id++;
    was_touched = in.touched != 0;
    if (in.touched) {                                       // first touch: active, id, x, y (uint16 each)
        uint16_t x = (uint16_t)(in.tx * TOUCH_W / W), y = (uint16_t)(in.ty * TOUCH_H / H);
        d[36] = 1; d[37] = touch_id; memcpy(d + 38, &x, 2); memcpy(d + 40, &y, 2);
    }
    uint64_t us = (uint64_t)(t * 1e6); memcpy(d + 48, &us, 8);
    float m[6];
    for (int i = 0; i < 3; i++) m[i] = (float)(ACCEL_SIGN[i] * in.accel[ACCEL_SRC[i]] / ACCEL_PER_G);
    for (int i = 0; i < 3; i++) m[3 + i] = (float)(GYRO_SIGN[i] * (in.gyro[GYRO_SRC[i]] - g_gyro_bias[GYRO_SRC[i]]) * GYRO_DPS_PER_UNIT);
    memcpy(d + 56, m, 24);
    auto p = dsu_packet(0x100002, d, 80);
    for (auto &s : g_subs) dsu_reply(s.addr, p);
}

// ---------------------------------------------------------------- sound: WASAPI loopback -> 48 kHz stereo s16 -> the pad
// Loopback delivers nothing while the PC is silent, so the main loop asks for exactly 800.8 frames per video frame and
// gets zeros when nothing is queued. A small jitter buffer (prefill) avoids clicks, and the resampler's ratio is nudged
// (at most 0.2%, inaudible) to hold the buffer level, since the PC's audio clock and the pad's screen clock drift apart.
static std::mutex g_amu;
static std::deque<int16_t> g_aq;                              // interleaved L,R
static double g_alast = 0;                                    // when the capture last delivered
static const size_t A_PREFILL = 1920, A_TARGET = 2400, A_MAX = 7200;   // frames: 40 ms, 50 ms, 150 ms

static void audio_push(const std::vector<int16_t> &lr) {
    std::lock_guard<std::mutex> lk(g_amu);
    g_aq.insert(g_aq.end(), lr.begin(), lr.end());
    g_alast = now_s();
}
static void audio_pop(int16_t *out, int frames) {
    std::lock_guard<std::mutex> lk(g_amu);
    static bool playing = false;
    size_t avail = g_aq.size() / 2;
    if (avail > A_MAX) { g_aq.erase(g_aq.begin(), g_aq.begin() + (avail - A_TARGET) * 2); avail = A_TARGET; }
    bool stale = now_s() - g_alast > 0.04;                    // the capture went quiet: play out what is left
    if (!playing && avail && (avail >= A_PREFILL || stale)) playing = true;
    size_t take = playing ? std::min(avail, (size_t)frames) : 0;
    for (size_t i = 0; i < take * 2; i++) { out[i] = g_aq.front(); g_aq.pop_front(); }
    memset(out + take * 2, 0, ((size_t)frames - take) * 4);
    if (playing && take < (size_t)frames) playing = false;    // ran dry: refill before going on
}
static void audio_thread() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (!g_quit) {
        ComPtr<IMMDeviceEnumerator> en; ComPtr<IMMDevice> dev; ComPtr<IAudioClient> ac; ComPtr<IAudioCaptureClient> cc;
        WAVEFORMATEX *wf = nullptr;
        bool ok = SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)en.GetAddressOf()))
               && SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))
               && SUCCEEDED(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void **)ac.GetAddressOf()))
               && SUCCEEDED(ac->GetMixFormat(&wf))
               && SUCCEEDED(ac->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 1000000, 0, wf, nullptr))
               && SUCCEEDED(ac->GetService(__uuidof(IAudioCaptureClient), (void **)cc.GetAddressOf()))
               && SUCCEEDED(ac->Start());
        if (!ok) { if (wf) CoTaskMemFree(wf); Sleep(1000); continue; }      // no device yet (or it changed): try again
        int ch = wf->nChannels, bits = wf->wBitsPerSample;
        double rate = wf->nSamplesPerSec;
        bool is_float = wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                        (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && ((WAVEFORMATEXTENSIBLE *)wf)->SubFormat.Data1 == 3);
        bool supported = ch >= 1 && ((is_float && bits == 32) || (!is_float && (bits == 16 || bits == 24 || bits == 32)));
        if (!supported) { fprintf(stderr, "audio: unsupported mix format (%d ch, %d bit): no sound\n", ch, bits); ac->Stop(); CoTaskMemFree(wf); Sleep(5000); continue; }
        double pos = 0, last[2] = { 0, 0 };
        std::vector<int16_t> out;
        for (;;) {
            if (g_quit) break;
            Sleep(5);
            HRESULT hr; UINT32 pk = 0;
            while (SUCCEEDED(hr = cc->GetNextPacketSize(&pk)) && pk) {
                BYTE *data; UINT32 n; DWORD fl;
                if (FAILED(hr = cc->GetBuffer(&data, &n, &fl, nullptr, nullptr))) break;
                size_t lvl; { std::lock_guard<std::mutex> lk(g_amu); lvl = g_aq.size() / 2; }
                double adj = std::max(-1.0, std::min(1.0, ((double)lvl - (double)A_TARGET) / (double)A_TARGET));
                double step = rate / 48000.0 * (1.0 + 0.002 * adj);            // input frames per output frame
                out.clear();
                bool silent = fl & AUDCLNT_BUFFERFLAGS_SILENT;
                for (UINT32 i = 0; i < n; i++) {
                    auto rd = [&](int c) -> double {
                        if (silent) return 0;
                        const BYTE *p = data + ((size_t)i * ch + c) * (size_t)(bits / 8);
                        if (is_float) return *(const float *)p;
                        if (bits == 16) return *(const int16_t *)p / 32768.0;
                        if (bits == 24) return (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) / 2147483648.0;
                        return *(const int32_t *)p / 2147483648.0;
                    };
                    double l = rd(0), r = ch > 1 ? rd(1) : l;
                    if (ch >= 6) { double c = rd(2) * 0.707; l = (l + c + rd(4) * 0.707) * 0.6; r = (r + c + rd(5) * 0.707) * 0.6; }   // 5.1: FL FR FC LFE BL BR
                    while (pos < 1) {                                               // linear resampling to 48 kHz
                        double ol = last[0] + (l - last[0]) * pos, orr = last[1] + (r - last[1]) * pos;
                        out.push_back((int16_t)std::lround(std::max(-1.0, std::min(1.0, ol)) * 32767));
                        out.push_back((int16_t)std::lround(std::max(-1.0, std::min(1.0, orr)) * 32767));
                        pos += step;
                    }
                    pos -= 1; last[0] = l; last[1] = r;
                }
                cc->ReleaseBuffer(n);
                if (!out.empty()) audio_push(out);
            }
            if (FAILED(hr)) break;                                                   // device gone or changed: open the new default
        }
        ac->Stop(); CoTaskMemFree(wf);
    }
    CoUninitialize();
}

// ---------------------------------------------------------------- main
// The sender has to hit each 16.7 ms refresh slot; a late frame makes the pad restart its decoder from a keyframe (a brief roll).
// So: high priority, and opt out of Windows' power throttling and of ignoring the 1 ms timer request.
#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif
static void tune_process() {
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE st = {};
    st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    st.StateMask = 0;                                       // 0 = do not throttle / do not ignore
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
}

// ---- touch screen -> mouse. The TV button switches it on and off (off by default: with it on, a touch clicks on your
// desktop, and the DSU touch for emulators is paused). Touch = left button at that point (drag works). The other hand
// holds the modifiers: ZL while touching = right click, L + drag up or down = scroll (config hand = left: ZR and R).
static bool g_left_handed = false;
static std::atomic<bool> g_mouse_on{false};
static double SCROLL_PER_PIXEL = 6.0;                  // wheel units per pad pixel of drag (120 = one notch)

static bool map_touch(int tx, int ty, LONG &ax, LONG &ay) {
    Geo g; { std::lock_guard<std::mutex> lk(g_geo_mu); g = g_geo; }
    if (!g.valid) return false;
    double u = std::max(0.0, std::min(1.0, (tx - g.ox) / (double)std::max(1, g.dw - 1)));      // touching the black bars: the edge
    double v = std::max(0.0, std::min(1.0, (ty - g.oy) / (double)std::max(1, g.dh - 1)));
    double X = g.mon.left + u * (g.mon.right - g.mon.left - 1), Y = g.mon.top + v * (g.mon.bottom - g.mon.top - 1);
    int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    ax = (LONG)((X - vx) * 65535.0 / std::max(1, vw - 1) + 0.5);
    ay = (LONG)((Y - vy) * 65535.0 / std::max(1, vh - 1) + 0.5);
    return true;
}
static void send_mouse(DWORD flags, LONG ax = 0, LONG ay = 0, DWORD data = 0) {
    INPUT i = {}; i.type = INPUT_MOUSE; i.mi.dx = ax; i.mi.dy = ay; i.mi.mouseData = data; i.mi.dwFlags = flags;
    SendInput(1, &i, sizeof i);
}
struct TouchMouse { bool down = false, scroll = false; int btn = 0, last_ty = 0; double acc = 0, last_t = 0; };
static void touch_release(TouchMouse &m) {
    if (!m.down) return;
    if (!m.scroll) send_mouse(m.btn ? MOUSEEVENTF_RIGHTUP : MOUSEEVENTF_LEFTUP);
    m.down = false;
}
static void touch_mouse(TouchMouse &m, const wupstream_input_t &in, double t) {
    if (!g_mouse_on) { touch_release(m); return; }
    const DWORD MOVE = MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | MOUSEEVENTF_MOVE;
    if (in.touched) {
        LONG ax, ay;
        if (!map_touch(in.tx, in.ty, ax, ay)) return;
        m.last_t = t;
        if (!m.down) {
            m.down = true; m.scroll = (in.buttons & (g_left_handed ? WUPSTREAM_R : WUPSTREAM_L)) != 0;
            m.btn = (in.buttons & (g_left_handed ? WUPSTREAM_ZR : WUPSTREAM_ZL)) ? 1 : 0;
            m.last_ty = in.ty; m.acc = 0;
            send_mouse(m.scroll ? MOVE : MOVE | (m.btn ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_LEFTDOWN), ax, ay);
        } else if (m.scroll) {                               // dragging down moves the content down, like a finger on a phone
            m.acc += (in.ty - m.last_ty) * SCROLL_PER_PIXEL; m.last_ty = in.ty;
            int n = (int)(m.acc / 30);
            if (n) { m.acc -= n * 30; send_mouse(MOUSEEVENTF_WHEEL, 0, 0, (DWORD)(n * 30)); }
        } else send_mouse(MOVE, ax, ay);
    } else if (m.down && t - m.last_t > 0.03) touch_release(m);   // (a short gap in the touch samples is not a release)
}
static void draw_dot(uint32_t *px, int cx, int cy, int r) {      // the "touch mouse is on" mark, top right
    for (int y = -r - 2; y <= r + 2; y++)
        for (int x = -r - 2; x <= r + 2; x++) {
            int d2 = x * x + y * y;
            if (d2 <= r * r) px[(size_t)(cy + y) * W + cx + x] = 0xff30d158u;
            else if (d2 <= (r + 2) * (r + 2)) px[(size_t)(cy + y) * W + cx + x] = 0xff000000u;
        }
}
static void enable_dpi_awareness() {                         // so desktop pixels, DXGI and SendInput all use the same units
    HMODULE u = GetModuleHandleA("user32.dll");
    auto fn = (BOOL(WINAPI *)(HANDLE))(void *)GetProcAddress(u, "SetProcessDpiAwarenessContext");
    if (!fn || !fn((HANDLE)-4)) SetProcessDPIAware();        // -4: per-monitor aware v2
}

// ---------------------------------------------------------------- config: wupscreen.ini next to the program
static const char *DEFAULT_CFG =
"# wupscreen settings. Lines starting with # are comments; delete a line to get its default.\n"
"# Restart wupscreen after changing anything. (Environment variables WUPSTREAM_* still override the encoder lines.)\n"
"\n"
"# Which GamePad: empty = the first one found on the network, or give its IP address.\n"
"pad_ip =\n"
"\n"
"# Which hand touches the screen. right: the left hand holds the modifiers (L scrolls while you drag, ZL right-clicks).\n"
"# left: the mirror image (R scrolls, ZR right-clicks).\n"
"hand = right\n"
"\n"
"# Start with touch-to-mouse on (the TV button switches it while running).\n"
"touch_mouse = off\n"
"\n"
"# Which monitor to stream: 0 = the first output of the graphics card the desktop is on, 1 = the next, ...\n"
"monitor = 0\n"
"\n"
"# Capture what the PC plays (default output device) and play it on the GamePad.\n"
"audio = on\n"
"\n"
"# Xbox layout: on = by position (Wii U A, the right button, becomes Xbox B); off = by letter.\n"
"positional_abxy = on\n"
"\n"
"# Dead zone of the sticks, 0 to 0.5 (fraction of full tilt).\n"
"stick_deadzone = 0.08\n"
"\n"
"# Size of the mouse cursor on the GamePad (1 = the picture's own scale).\n"
"cursor_size = 1.6\n"
"\n"
"# Scroll speed while dragging with L (or R): 6 = about one wheel notch per 20 pixels of drag.\n"
"scroll_speed = 6\n"
"\n"
"# Video encoder: x264 options as key=value:key=value. The default is a rolling intra refresh, which clears the\n"
"# picture's accumulated errors without a keyframe roll.\n"
"encoder = intra-refresh=1:keyint=20\n"
"\n"
"# Quality (crf: lower is better, default 18) and the most data per second in kbit/s (default 10000).\n"
"# crf = 18\n"
"# kbps = 10000\n";

static std::map<std::string, std::string> g_cfg;
static std::string g_pad_ip;
static bool g_audio_on = true;
static std::string trim(const std::string &s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
static std::string lower(std::string s) { for (auto &c : s) c = (char)tolower((unsigned char)c); return s; }
static std::string cfg_str(const char *k, const char *def) { auto it = g_cfg.find(k); return it == g_cfg.end() || it->second.empty() ? def : it->second; }
static double cfg_num(const char *k, double def) {
    auto it = g_cfg.find(k);
    if (it == g_cfg.end() || it->second.empty()) return def;
    char *e; double v = strtod(it->second.c_str(), &e);
    return e == it->second.c_str() ? def : v;
}
static bool cfg_bool(const char *k, bool def) {
    std::string v = lower(cfg_str(k, ""));
    if (v == "on" || v == "true" || v == "yes" || v == "1") return true;
    if (v == "off" || v == "false" || v == "no" || v == "0") return false;
    return def;
}
static void apply_config() {
    char p[MAX_PATH]; DWORD n = GetModuleFileNameA(nullptr, p, MAX_PATH);
    std::string path(p, n); size_t k = path.find_last_of("\\/");
    path = (k == std::string::npos ? "" : path.substr(0, k + 1)) + "wupscreen.ini";
    std::ifstream f(path);
    if (!f) {                                                // first run: write the defaults for the user to edit
        std::ofstream o(path);
        if (o) { o << DEFAULT_CFG; printf("wrote the settings file %s\n", path.c_str()); }
    } else {
        std::string line;
        while (std::getline(f, line)) {
            line = trim(line);
            size_t e = line.find('=');
            if (line.empty() || line[0] == '#' || line[0] == ';' || e == std::string::npos) continue;
            g_cfg[lower(trim(line.substr(0, e)))] = trim(line.substr(e + 1));
        }
    }
    g_pad_ip = cfg_str("pad_ip", "");
    g_left_handed = lower(cfg_str("hand", "right")) == "left";
    g_mouse_on = cfg_bool("touch_mouse", false);
    g_monitor = std::max(0, (int)cfg_num("monitor", 0));
    g_audio_on = cfg_bool("audio", true);
    POSITIONAL_ABXY = cfg_bool("positional_abxy", true);
    DEADZONE = std::max(0.0, std::min(0.5, cfg_num("stick_deadzone", 0.08)));
    CURSOR_BOOST = std::max(0.5, std::min(4.0, cfg_num("cursor_size", 1.6)));
    SCROLL_PER_PIXEL = std::max(0.5, cfg_num("scroll_speed", 6.0));
    // the library reads its encoder settings from the environment; a variable set by the user wins over the file
    if (!getenv("WUPSTREAM_X264")) _putenv_s("WUPSTREAM_X264", cfg_str("encoder", "intra-refresh=1:keyint=20").c_str());
    if (!getenv("WUPSTREAM_CRF") && g_cfg.count("crf") && !g_cfg["crf"].empty()) _putenv_s("WUPSTREAM_CRF", g_cfg["crf"].c_str());
    if (!getenv("WUPSTREAM_KBPS") && g_cfg.count("kbps") && !g_cfg["kbps"].empty()) _putenv_s("WUPSTREAM_KBPS", g_cfg["kbps"].c_str());
}

// ---- input thread: the pad sends a report about every 5 ms; handling them here (not in the 60 Hz video loop) gives
// buttons less latency and DSU clients a gyro signal sampled at the pad's own rate.
static PVIGEM_CLIENT g_vg = nullptr;
static PVIGEM_TARGET g_x360 = nullptr;
static bool g_dsu_on = false, g_motion_debug = false;
static double g_cal_angle = 0;

// Learn the gyro's zero-rate offset: when all three axes stay within a narrow band for 0.5 s (the pad is lying still),
// the mean is the offset. (Noise at rest here is about +-40 units; the offset about 180.)
static void update_gyro_bias(const wupstream_input_t &in, double t) {
    static double t0 = 0, sum[3], lo[3], hi[3]; static int n = 0; static bool have = false;
    if (n == 0) { t0 = t; for (int i = 0; i < 3; i++) { sum[i] = 0; lo[i] = 1e9; hi[i] = -1e9; } }
    for (int i = 0; i < 3; i++) { sum[i] += in.gyro[i]; lo[i] = std::min(lo[i], (double)in.gyro[i]); hi[i] = std::max(hi[i], (double)in.gyro[i]); }
    n++;
    if (t - t0 < 0.5) return;
    bool still = true;
    for (int i = 0; i < 3; i++) if (hi[i] - lo[i] > 150 || std::fabs(sum[i] / n - g_gyro_bias[i]) > 600) still = false;
    if (still) {
        for (int i = 0; i < 3; i++) g_gyro_bias[i] = have ? g_gyro_bias[i] * 0.5 + sum[i] / n * 0.5 : sum[i] / n;
        have = true;
    }
    n = 0;
}
static void input_thread(wupstream *pad) {
    wupstream_input_t in;
    int last_seq = -1;
    double last_pub = 0, last_dbg = 0, cal_sum[3] = { 0, 0, 0 }, cal_last = now_s();
    bool cal_on = false, was_tv = false;
    TouchMouse tm;
    while (!g_quit) {
        if (wupstream_input(pad, &in)) { g_quit = true; break; }          // the pad is gone
        int seq = in.report[0] | in.report[1] << 8;
        double t = now_s();
        if (seq == last_seq && t - last_pub < 0.05) { Sleep(1); continue; }   // nothing new
        last_seq = seq; last_pub = t;
        if ((in.buttons & (WUPSTREAM_HOME | WUPSTREAM_MINUS)) == (WUPSTREAM_HOME | WUPSTREAM_MINUS)) { g_quit = true; break; }
        update_gyro_bias(in, t);
        bool tv = (in.buttons & WUPSTREAM_TV) != 0;
        if (tv && !was_tv) { g_mouse_on = !g_mouse_on; printf("touch mouse: %s\n", g_mouse_on ? "on" : "off"); }
        was_tv = tv;
        touch_mouse(tm, in, t);
        if (g_x360) vigem_target_x360_update(g_vg, g_x360, make_report(in));
        if (g_dsu_on) { wupstream_input_t din = in; if (g_mouse_on) din.touched = 0; dsu_publish(din); }   // (the touch is the mouse's now)
        if (g_motion_debug && t - last_dbg > 0.25) {
            last_dbg = t;
            printf("accel %6d %6d %6d   gyro %9d %9d %9d   (bias %4.0f %4.0f %4.0f)\n", in.accel[0], in.accel[1], in.accel[2],
                   in.gyro[0], in.gyro[1], in.gyro[2], g_gyro_bias[0], g_gyro_bias[1], g_gyro_bias[2]);
        }
        if (g_cal_angle > 0) {                                  // hold ZR, turn the pad g_cal_angle degrees about one axis, release
            if (in.buttons & WUPSTREAM_ZR) {
                if (!cal_on) { cal_on = true; cal_sum[0] = cal_sum[1] = cal_sum[2] = 0; }
                for (int i = 0; i < 3; i++) cal_sum[i] += (in.gyro[i] - g_gyro_bias[i]) * (t - cal_last);
            } else if (cal_on) {
                cal_on = false;
                int k = 0; for (int i = 1; i < 3; i++) if (std::fabs(cal_sum[i]) > std::fabs(cal_sum[k])) k = i;
                printf("integrated gyro: %.0f %.0f %.0f -> axis %d moved most; GYRO_DPS_PER_UNIT = %.9f (sign %s)\n",
                       cal_sum[0], cal_sum[1], cal_sum[2], k, g_cal_angle / std::fabs(cal_sum[k]), cal_sum[k] < 0 ? "negative" : "positive");
            }
            cal_last = t;
        }
        Sleep(1);
    }
}

int main(int argc, char **argv) {
    tune_process();
    enable_dpi_awareness();
    apply_config();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--motion-debug")) g_motion_debug = true;
        else if (!strcmp(argv[i], "--mouse")) g_mouse_on = true;
        else if (!strcmp(argv[i], "--pad") && i + 1 < argc) g_pad_ip = argv[++i];
        else if (!strcmp(argv[i], "--gyro-cal") && i + 1 < argc) g_cal_angle = atof(argv[++i]);
    }
    printf("looking for a GamePad...\n");
    wupstream *pad = wupstream_open(g_pad_ip.empty() ? nullptr : g_pad_ip.c_str(), 30000);
    if (!pad) { printf("none found: is WUP Stream open on the GamePad, on the same network?\n"); return 1; }
    g_pad = pad;
    printf("connected; HOME+MINUS quits\n");

    g_vg = vigem_alloc();
    if (g_vg && VIGEM_SUCCESS(vigem_connect(g_vg))) {
        g_x360 = vigem_target_x360_alloc();
        if (!VIGEM_SUCCESS(vigem_target_add(g_vg, g_x360))) { vigem_target_free(g_x360); g_x360 = nullptr; }
        else vigem_target_x360_register_notification(g_vg, g_x360, on_rumble, nullptr);
    }
    if (!g_x360) fprintf(stderr, "ViGEm: could not create the virtual pad\n");

    std::thread dsu;
    g_dsu = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in me = {}; me.sin_family = AF_INET; me.sin_port = htons(DSU_PORT); me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    DWORD to = 100; setsockopt(g_dsu, SOL_SOCKET, SO_RCVTIMEO, (const char *)&to, sizeof to);
    if (g_dsu != INVALID_SOCKET && !bind(g_dsu, (sockaddr *)&me, sizeof me)) { dsu = std::thread(dsu_server); g_dsu_on = true; }
    else fprintf(stderr, "DSU: could not bind 127.0.0.1:%d (another DSU server running?): no motion output\n", DSU_PORT);

    std::thread cap(capture_thread), inp(input_thread, pad), snd;
    if (g_audio_on) snd = std::thread(audio_thread);
    std::vector<uint32_t> frame(W * H);
    static int16_t abuf[802 * 2];
    double due = 0;
    while (!g_quit) {
        { std::lock_guard<std::mutex> lk(g_mu); frame = g_latest; }
        if (g_mouse_on) draw_dot(frame.data(), W - 20, 20, 7);
        due += 48000 / 59.94; int n = (int)due; due -= n;
        if (wupstream_frame(pad, frame.data(), W * 4, WUPSTREAM_BGRA) || (audio_pop(abuf, n), wupstream_audio(pad, abuf, n))) break;
    }
    g_quit = true;
    inp.join();
    if (g_x360) vigem_target_x360_unregister_notification(g_x360);
    g_pad = nullptr;
    cap.join();
    if (snd.joinable()) snd.join();
    if (g_dsu != INVALID_SOCKET) closesocket(g_dsu);
    if (dsu.joinable()) dsu.join();
    wupstream_close(pad);
    if (g_x360) { vigem_target_remove(g_vg, g_x360); vigem_target_free(g_x360); }
    if (g_vg) { vigem_disconnect(g_vg); vigem_free(g_vg); }
    return 0;
}
