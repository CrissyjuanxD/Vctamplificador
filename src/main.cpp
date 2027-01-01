#include "engine.h"
#include "version.h"

#include <windowsx.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>
#include <cmath>
#include <cwchar>

namespace gp = Gdiplus;

namespace {

const wchar_t kClass[] = L"VCTAmplificadorVentana";
const wchar_t kTitle[] = L"VCT Amplificador";
const wchar_t kKey[] = L"Software\\VCTAmplificador";
const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr int kMin = 100, kMax = 1000, kW = 370, kH = 322, kPoints = 48;
constexpr float kTrackL = 30, kTrackR = 340, kTrackY = 152;
enum Cmd { CmdOpen = 1, CmdExit, CmdAutostart, CmdBass, CmdPreset = 1000 };
enum class Hit { None, Slider, Minus, Plus, Theme };

Engine g_engine;
HWND g_wnd;
UINT g_dpi = 96, g_msgShow, g_msgTaskbar;
int g_level = 100;
bool g_dark = true, g_bass = true, g_drag = false, g_ended = false;
Hit g_hover = Hit::None;
float g_wave[kPoints] = {};
Engine::State g_shown = Engine::State::Idle;

DWORD readSetting(const wchar_t* name, DWORD def) {
    DWORD v = 0, size = sizeof(v);
    return RegGetValueW(HKEY_CURRENT_USER, kKey, name, RRF_RT_REG_DWORD, nullptr, &v, &size) ? def : v;
}
void writeSetting(const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, kKey, name, REG_DWORD, &v, sizeof(v));
}

bool autostart() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"VCTAmplificador", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == 0;
}
void writeAutostart(bool on) {
    if (!on) { RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"VCTAmplificador"); return; }
    wchar_t path[MAX_PATH], cmd[MAX_PATH + 16];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    swprintf(cmd, MAX_PATH + 16, L"\"%ls\" --tray", path);
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"VCTAmplificador", REG_SZ, cmd, DWORD((wcslen(cmd) + 1) * sizeof(wchar_t)));
}

void tray(DWORD op, const wchar_t* info = nullptr) {
    NOTIFYICONDATAW n = {};
    n.cbSize = sizeof(n);
    n.hWnd = g_wnd;
    n.uID = 1;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    swprintf(n.szTip, 128, L"VCT Amplificador: %d%%", g_level);
    if (info) {
        n.uFlags |= NIF_INFO;
        n.dwInfoFlags = NIIF_INFO;
        wcscpy(n.szInfoTitle, kTitle);
        wcsncpy(n.szInfo, info, 255);
    }
    Shell_NotifyIconW(op, &n);
}

void repaint() { InvalidateRect(g_wnd, nullptr, FALSE); }

void setLevel(int v) {
    v = std::clamp(v, kMin, kMax);
    if (v == g_level) return;
    g_level = v;
    g_engine.setGain(float(v) / 100.0f);
    if (!g_drag) { writeSetting(L"Level", DWORD(v)); tray(NIM_MODIFY); }
    repaint();
}

void applyTitleBar() {
    const BOOL dark = g_dark;
    DwmSetWindowAttribute(g_wnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
}

void showWindow() {
    ShowWindow(g_wnd, IsIconic(g_wnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g_wnd);
}

const wchar_t* statusText() {
    switch (g_engine.state()) {
        case Engine::State::Idle: return L"Volumen normal de Windows";
        case Engine::State::Starting: return L"Preparando el audio…";
        case Engine::State::Active:
            return g_level > 300 ? L"Amplificando · nivel alto, cuida tus parlantes" : L"Amplificando todo el sistema";
        case Engine::State::NoDevice: return L"No hay ningún dispositivo de audio";
        case Engine::State::Unsupported: return L"Necesita Windows 10 versión 2004 o posterior";
        case Engine::State::Error: break;
    }
    static wchar_t buf[96];
    swprintf(buf, 96, L"No se pudo amplificar (0x%08lX). Reintentando…", static_cast<unsigned long>(g_engine.lastError()));
    return buf;
}

// ---- Dibujo (coordenadas a 96 ppp) ----
void roundBar(gp::Graphics& g, const gp::Brush& b, float x, float y, float w, float h) {
    gp::GraphicsPath p;
    const float d = min(w, h);
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
    g.FillPath(&b, &p);
}

void text(gp::Graphics& g, const wchar_t* s, float size, int style, gp::Color c, gp::RectF r, bool center = true) {
    gp::FontFamily fam(L"Segoe UI");
    gp::Font font(fam.IsAvailable() ? &fam : gp::FontFamily::GenericSansSerif(), size, style, gp::UnitPixel);
    gp::StringFormat f;
    f.SetAlignment(center ? gp::StringAlignmentCenter : gp::StringAlignmentNear);
    f.SetLineAlignment(gp::StringAlignmentCenter);
    gp::SolidBrush b(c);
    g.DrawString(s, -1, &font, r, &f, &b);
}

void speaker(gp::Graphics& g, float x, float y, int waves, gp::Color c) {
    gp::SolidBrush b(c);
    const gp::PointF p[] = {{x, y - 4}, {x + 5, y - 4}, {x + 12, y - 11}, {x + 12, y + 11}, {x + 5, y + 4}, {x, y + 4}};
    g.FillPolygon(&b, p, 6);
    gp::Pen pen(c, 2.2f);
    pen.SetLineCap(gp::LineCapRound, gp::LineCapRound, gp::DashCapRound);
    for (int i = 0; i < waves; ++i) {
        const float r = 5.0f + 5.0f * float(i);
        g.DrawArc(&pen, x + 11 - r + 3, y - r, 2 * r, 2 * r, -48, 96);
    }
}

void draw(gp::Graphics& g) {
    const gp::Color bg = g_dark ? gp::Color(43, 48, 51) : gp::Color(246, 248, 250);
    const gp::Color fg = g_dark ? gp::Color(236, 239, 241) : gp::Color(38, 44, 48);
    const gp::Color muted = g_dark ? gp::Color(166, 176, 182) : gp::Color(92, 102, 110);
    const gp::Color track = g_dark ? gp::Color(78, 87, 92) : gp::Color(208, 215, 221);
    const gp::Color blue = g_dark ? gp::Color(53, 195, 247) : gp::Color(0, 128, 190);
    g.Clear(bg);
    gp::SolidBrush accent(blue);

    const float bars[] = {14, 24, 34, 18};
    for (int i = 0; i < 4; ++i) roundBar(g, accent, 24.0f + 8.0f * float(i), 41 - bars[i] / 2, 5.5f, bars[i]);
    text(g, kTitle, 23, gp::FontStyleBold, blue, {60, 22, 250, 38}, false);

    // Sol o luna: cambia el tema.
    const float cx = 336, cy = 41;
    gp::SolidBrush sun(gp::Color(255, 193, 7)), moon(gp::Color(84, 96, 108));
    if (g_dark) {
        g.FillEllipse(&sun, cx - 6, cy - 6, 12.0f, 12.0f);
        gp::Pen ray(gp::Color(255, 193, 7), 2.4f);
        ray.SetLineCap(gp::LineCapRound, gp::LineCapRound, gp::DashCapRound);
        for (int i = 0; i < 8; ++i) {
            const float a = float(i) * 0.785398f, c = std::cos(a), s = std::sin(a);
            g.DrawLine(&ray, cx + c * 9.5f, cy + s * 9.5f, cx + c * 12.5f, cy + s * 12.5f);
        }
    } else {
        gp::SolidBrush cut(bg);
        g.FillEllipse(&moon, cx - 10, cy - 10, 20.0f, 20.0f);
        g.FillEllipse(&cut, cx - 4, cy - 13, 19.0f, 19.0f);
    }

    text(g, L"Sube el volumen de todo el sistema:\njuegos, videos, música y más.", 14, gp::FontStyleRegular, fg, {20, 72, 330, 46});

    const float t = float(g_level - kMin) / float(kMax - kMin), x = kTrackL + (kTrackR - kTrackL) * t;
    gp::SolidBrush rest(track);
    roundBar(g, rest, kTrackL, kTrackY - 3, kTrackR - kTrackL, 6);
    if (x - kTrackL > 6) roundBar(g, accent, kTrackL, kTrackY - 3, x - kTrackL, 6);
    const float r = g_drag || g_hover == Hit::Slider ? 13.0f : 11.5f;
    gp::SolidBrush glow(gp::Color(60, blue.GetR(), blue.GetG(), blue.GetB()));
    g.FillEllipse(&glow, x - r - 3, kTrackY - r - 3, 2 * r + 6, 2 * r + 6);
    g.FillEllipse(&accent, x - r, kTrackY - r, 2 * r, 2 * r);

    speaker(g, 32, 200, 1, muted);
    speaker(g, 310, 200, 3, muted);
    wchar_t pct[16];
    swprintf(pct, 16, L"%d%%", g_level);
    text(g, pct, 22, gp::FontStyleBold, blue, {135, 182, 100, 36});
    gp::Pen minus(g_hover == Hit::Minus ? blue : muted, 3), plus(g_hover == Hit::Plus ? blue : muted, 3);
    g.DrawLine(&minus, 113.0f, 200.0f, 125.0f, 200.0f);
    g.DrawLine(&plus, 245.0f, 200.0f, 257.0f, 200.0f);
    g.DrawLine(&plus, 251.0f, 194.0f, 251.0f, 206.0f);

    // Nivel real de salida de los ultimos segundos.
    gp::PointF pts[kPoints];
    for (int i = 0; i < kPoints; ++i)
        pts[i] = {float(kW) * float(i) / float(kPoints - 1), 256 - g_wave[i] * 25 * (i % 2 ? 1.0f : -1.0f)};
    gp::Pen wave(muted, 2);
    wave.SetLineJoin(gp::LineJoinRound);
    g.DrawLines(&wave, pts, kPoints);

    text(g, statusText(), 12, gp::FontStyleRegular, muted, {10, 290, 350, 22});
}

void paint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    RECT rc;
    GetClientRect(h, &rc);
    if (rc.right > 0 && rc.bottom > 0) {
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        {
            gp::Graphics g(mem);
            g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
            g.SetPixelOffsetMode(gp::PixelOffsetModeHalf);
            g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
            g.ScaleTransform(float(g_dpi) / 96, float(g_dpi) / 96);
            draw(g);
        }
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
    }
    EndPaint(h, &ps);
}

Hit hitTest(float x, float y) {
    if (x > 318 && y > 22 && y < 60) return Hit::Theme;
    if (std::fabs(y - kTrackY) < 17 && x > kTrackL - 15 && x < kTrackR + 15) return Hit::Slider;
    if (y > 182 && y < 218) {
        if (x > 102 && x < 136) return Hit::Minus;
        if (x > 234 && x < 268) return Hit::Plus;
    }
    return Hit::None;
}

int levelAt(float x) {
    const float t = (x - kTrackL) / (kTrackR - kTrackL);
    return int(std::lround((float(kMin) + t * float(kMax - kMin)) / 5)) * 5;
}

void trayMenu() {
    HMENU m = CreatePopupMenu(), p = CreatePopupMenu();
    for (int v = 100; v <= kMax; v += 100) {
        wchar_t s[32];
        swprintf(s, 32, v == 100 ? L"%d%% (normal)" : L"%d%%", v);
        AppendMenuW(p, MF_STRING | (v == g_level ? MF_CHECKED : 0), UINT_PTR(CmdPreset + v), s);
    }
    AppendMenuW(m, MF_STRING, CmdOpen, L"Abrir");
    AppendMenuW(m, MF_POPUP, reinterpret_cast<UINT_PTR>(p), L"Nivel");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (g_bass ? MF_CHECKED : 0), CmdBass, L"Proteger parlantes (quita graves muy profundos)");
    AppendMenuW(m, MF_STRING | (autostart() ? MF_CHECKED : 0), CmdAutostart, L"Iniciar con Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CmdExit, L"Salir");
    SetMenuDefaultItem(m, CmdOpen, FALSE);
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_wnd);
    TrackPopupMenu(m, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_wnd, nullptr);
    PostMessageW(g_wnd, WM_NULL, 0, 0);
    DestroyMenu(m);
}

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == g_msgShow && msg) { showWindow(); return 0; }
    if (msg == g_msgTaskbar && msg) { tray(NIM_ADD); return 0; }
    const float scale = 96.0f / float(g_dpi);
    const float mx = float(GET_X_LPARAM(l)) * scale, my = float(GET_Y_LPARAM(l)) * scale;
    switch (msg) {
        case WM_PAINT: paint(h); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_TIMER: {
            const float peak = g_engine.takePeak();
            const auto st = g_engine.state();
            if (!IsWindowVisible(h) || IsIconic(h)) return 0;
            bool dirty = st != g_shown;
            g_shown = st;
            for (float v : g_wave) dirty |= v > 0.004f;
            std::copy(g_wave + 1, g_wave + kPoints, g_wave);
            g_wave[kPoints - 1] = st == Engine::State::Active ? min(1.0f, peak) : 0.0f;
            if (dirty || g_wave[kPoints - 1] > 0.004f) repaint();
            return 0;
        }
        case WM_LBUTTONDOWN:
            switch (hitTest(mx, my)) {
                case Hit::Slider: g_drag = true; SetCapture(h); setLevel(levelAt(mx)); repaint(); break;
                case Hit::Minus: setLevel(g_level - 10); break;
                case Hit::Plus: setLevel(g_level + 10); break;
                case Hit::Theme:
                    g_dark = !g_dark;
                    writeSetting(L"Dark", g_dark);
                    applyTitleBar();
                    repaint();
                    break;
                case Hit::None: break;
            }
            return 0;
        case WM_LBUTTONDBLCLK: return proc(h, WM_LBUTTONDOWN, w, l);
        case WM_MOUSEMOVE: {
            if (g_drag) { setLevel(levelAt(mx)); return 0; }
            const Hit hit = hitTest(mx, my);
            if (hit != g_hover) { g_hover = hit; repaint(); }
            TRACKMOUSEEVENT t = {sizeof(t), TME_LEAVE, h, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE: g_hover = Hit::None; repaint(); return 0;
        case WM_LBUTTONUP: if (g_drag) ReleaseCapture(); return 0;
        case WM_CAPTURECHANGED:
            if (g_drag) {
                g_drag = false;
                writeSetting(L"Level", DWORD(g_level));
                tray(NIM_MODIFY);
                repaint();
            }
            return 0;
        case WM_MOUSEWHEEL: setLevel(g_level + (GET_WHEEL_DELTA_WPARAM(w) > 0 ? 10 : -10)); return 0;
        case WM_KEYDOWN:
            switch (w) {
                case VK_RIGHT: case VK_UP: setLevel(g_level + 10); break;
                case VK_LEFT: case VK_DOWN: setLevel(g_level - 10); break;
                case VK_PRIOR: setLevel(g_level + 50); break;
                case VK_NEXT: setLevel(g_level - 50); break;
                case VK_HOME: setLevel(kMin); break;
                case VK_END: setLevel(kMax); break;
                case VK_ESCAPE: SendMessageW(h, WM_CLOSE, 0, 0); break;
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, g_hover == Hit::None ? IDC_ARROW : IDC_HAND));
                return TRUE;
            }
            break;
        case WM_DPICHANGED: {
            g_dpi = HIWORD(w);
            const RECT* r = reinterpret_cast<const RECT*>(l);
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            repaint();
            return 0;
        }
        case WM_TRAY:
            if (l == WM_LBUTTONUP) showWindow();
            else if (l == WM_RBUTTONUP) trayMenu();
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(w);
            if (id == CmdOpen) showWindow();
            else if (id == CmdExit) DestroyWindow(h);
            else if (id == CmdAutostart) writeAutostart(!autostart());
            else if (id == CmdBass) {
                g_bass = !g_bass;
                writeSetting(L"BassCut", g_bass);
                g_engine.setBassCut(g_bass);
            } else if (id > CmdPreset) setLevel(id - CmdPreset);
            return 0;
        }
        case WM_CLOSE:
            // Cerrar solo oculta; se termina con "Salir" en la bandeja.
            ShowWindow(h, SW_HIDE);
            if (!readSetting(L"TrayHint", 0)) {
                writeSetting(L"TrayHint", 1);
                tray(NIM_MODIFY, L"Sigo funcionando en segundo plano. Para cerrarme del todo: clic derecho en este icono y Salir.");
            }
            return 0;
        case WM_ENDSESSION:
            if (w && !g_ended) { g_ended = true; g_engine.stop(); }
            return 0;
        case WM_DESTROY:
            KillTimer(h, 1);
            tray(NIM_DELETE);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, w, l);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
    g_msgShow = RegisterWindowMessageW(L"VCTAmplificador.Mostrar");
    g_msgTaskbar = RegisterWindowMessageW(L"TaskbarCreated");
    HANDLE once = CreateMutexW(nullptr, FALSE, L"Local\\VCTAmplificador");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        AllowSetForegroundWindow(ASFW_ANY);
        PostMessageW(HWND_BROADCAST, g_msgShow, 0, 0);
        return 0;
    }

    gp::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    gp::GdiplusStartup(&token, &input, nullptr);

    g_level = std::clamp(int(readSetting(L"Level", kMin)), kMin, kMax);
    g_dark = readSetting(L"Dark", 1) != 0;
    g_bass = readSetting(L"BassCut", 1) != 0;
    if (autostart()) writeAutostart(true);  // por si el .exe cambio de carpeta

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = proc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    g_wnd = CreateWindowExW(0, kClass, kTitle, style, CW_USEDEFAULT, CW_USEDEFAULT, kW, kH, nullptr, nullptr, inst, nullptr);
    if (!g_wnd) return 1;
    g_dpi = GetDpiForWindow(g_wnd);
    RECT rc = {0, 0, MulDiv(kW, int(g_dpi), 96), MulDiv(kH, int(g_dpi), 96)};
    AdjustWindowRectExForDpi(&rc, style, FALSE, 0, g_dpi);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(MonitorFromWindow(g_wnd, MONITOR_DEFAULTTOPRIMARY), &mi);
    const int ww = rc.right - rc.left, wh = rc.bottom - rc.top;
    SetWindowPos(g_wnd, nullptr, (mi.rcWork.left + mi.rcWork.right - ww) / 2,
                 (mi.rcWork.top + mi.rcWork.bottom - wh) / 2, ww, wh, SWP_NOZORDER | SWP_NOACTIVATE);
    applyTitleBar();
    tray(NIM_ADD);

    g_engine.setGain(float(g_level) / 100.0f);
    g_engine.setBassCut(g_bass);
    g_engine.start();
    SetTimer(g_wnd, 1, 50, nullptr);
    if (!wcsstr(cmd, L"--tray")) showWindow();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g_engine.stop();
    gp::GdiplusShutdown(token);
    CloseHandle(once);
    return 0;
}
