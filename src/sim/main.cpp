// Симулятор. Без параметров открывает окно; с --shot работает без окна:
//   program --signal square --keys "auto wait500 ok up*5 menu" --shot out.png
// Вместо --signal можно дать команду генератора из tools/generator: --gen "square 10 500".
// С --remote ПОРТ изображает OpenOCD с подключённым прибором, для tools/scope.py.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>

#include "core/app.hpp"
#include "core/hal.hpp"
#include "sim/debugger.hpp"
#include "sim/sim.hpp"

extern "C" volatile remote::Box remoteBox;

namespace {
constexpr int kScale = 3, kBtnH = 44, kGap = 4;
// Как на приборе: DMA до 15 млн/с, поиск 6 тактов на выборку (в симуляторе это половина kScanCost).
constexpr uint32_t kMinPeriod = hal::kFastDmaPeriod, kScanCost = 12, kDrawSafe = 48;
struct Btn { int key; const char* name; const wchar_t* label; WPARAM vk; };
const Btn kButtons[12] = {                   // как на корпусе
    {1, "acdc", L"AC/DC [C]", 'C'},      {2, "up", L"\u25B2", VK_UP},
    {3, "menu", L"MENU [M]", 'M'},       {4, "run", L"RUN/STOP [R]", 'R'},
    {5, "left", L"\u25C4", VK_LEFT},     {6, "ok", L"MODE/OK [Enter]", VK_RETURN},
    {7, "right", L"\u25BA", VK_RIGHT},   {8, "auto", L"AUTO [A]", 'A'},
    {9, "probe", L"1X/10X [X]", 'X'},    {10, "down", L"\u25BC", VK_DOWN},
    {11, "trig", L"TRIG [T]", 'T'},      {12, "half", L"50% [H]", 'H'}};

dso::App app;
int current = 0, mouseKey = 0, shots = 0;

void runMs(double ms) {
    const uint64_t end = hal::now() + uint64_t(ms * hal::kCpuHz / 1000);
    while (hal::now() < end) app.tick();
}
RECT btnRect(int i) {
    const int w = sim::kW * kScale / 4;
    const int x = i % 4 * w, y = sim::kH * kScale + i / 4 * kBtnH;
    return {x + kGap, y + kGap, x + w - kGap, y + kBtnH - kGap};
}
void choose(HWND h, int i) {
    const auto& s = sim::signals();
    current = (i + int(s.size())) % int(s.size());
    sim::setSignal(s[size_t(current)].volts);
    const std::string t = "open-dsoPro | F2/F3: " + s[size_t(current)].title + " | P: screenshot";
    SetWindowTextA(h, t.c_str());
}
void setKey(int key, bool down) {
    const uint16_t bit = uint16_t(1u << (key - 1));
    sim::keysDown = uint16_t(down ? sim::keysDown | bit : sim::keysDown & ~bit);
}
void paint(HWND h) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(h, &ps);
    struct { BITMAPINFOHEADER hd; DWORD mask[3]; } bi{};
    bi.hd.biSize = sizeof bi.hd;
    bi.hd.biWidth = sim::kW;
    bi.hd.biHeight = -sim::kH;
    bi.hd.biPlanes = 1;
    bi.hd.biBitCount = 16;
    bi.hd.biCompression = BI_BITFIELDS;
    bi.mask[0] = 0xF800; bi.mask[1] = 0x07E0; bi.mask[2] = 0x001F;
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, 0, 0, sim::kW * kScale, sim::kH * kScale, 0, 0, sim::kW, sim::kH, sim::screen,
                  reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, SRCCOPY);
    SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(dc, TRANSPARENT);
    for (int i = 0; i < 12; ++i) {
        RECT r = btnRect(i);
        const bool on = sim::keysDown >> i & 1;
        DrawFrameControl(dc, &r, DFC_BUTTON, UINT(DFCS_BUTTONPUSH | (on ? DFCS_PUSHED : 0)));
        DrawTextW(dc, kButtons[i].label, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    EndPaint(h, &ps);
}
LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_KEYDOWN:
        case WM_KEYUP:
            for (const auto& b : kButtons) if (b.vk == w) setKey(b.key, m == WM_KEYDOWN);
            if (m == WM_KEYDOWN && w == VK_F3) choose(h, current + 1);
            if (m == WM_KEYDOWN && w == VK_F2) choose(h, current - 1);
            if (m == WM_KEYDOWN && w == 'P' && !(l & (1 << 30))) sim::savePng("screen" + std::to_string(++shots) + ".png");
            return 0;
        case WM_LBUTTONDOWN:
            for (int i = 0; i < 12; ++i) {
                RECT r = btnRect(i);
                if (PtInRect(&r, {short(LOWORD(l)), short(HIWORD(l))})) { mouseKey = i + 1; setKey(mouseKey, true); SetCapture(h); }
            }
            return 0;
        case WM_LBUTTONUP:
            if (mouseKey) { setKey(mouseKey, false); mouseKey = 0; ReleaseCapture(); }
            return 0;
        case WM_KILLFOCUS: sim::keysDown = 0; return 0;
        case WM_PAINT: paint(h); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int headless(const std::string& keys, const std::string& shot) {
    runMs(300);
    std::istringstream in(keys);
    for (std::string k; in >> k;) {
        if (k.rfind("wait", 0) == 0) { runMs(std::atof(k.c_str() + 4)); continue; }
        // «ok+» = долгое нажатие, «up*5» = пять раз, «trig:up*5» = то же с зажатой TRIG
        int with = 0;
        if (const auto colon = k.find(':'); colon != std::string::npos) {
            for (const auto& b : kButtons) if (k.substr(0, colon) == b.name) with = b.key;
            if (!with) { std::fprintf(stderr, "unknown key: %s\n", k.c_str()); return 2; }
            k.erase(0, colon + 1);
            if (k.empty()) { setKey(with, true); continue; }   // «trig:» остаётся зажатой до снимка
        }
        const bool hold = k.back() == '+';
        if (hold) k.pop_back();
        int times = 1;
        if (const auto star = k.find('*'); star != std::string::npos) { times = std::atoi(k.c_str() + star + 1); k.resize(star); }
        int code = 0;
        for (const auto& b : kButtons) if (k == b.name) code = b.key;
        if (!code) { std::fprintf(stderr, "unknown key: %s\n", k.c_str()); return 2; }
        if (with) { setKey(with, true); runMs(40); }
        while (times-- > 0) { setKey(code, true); runMs(hold ? 900 : 40); setKey(code, false); runMs(40); }
        if (with) { setKey(with, false); runMs(150); }
    }
    runMs(700);
    for (int i = 0; i < 200'000 && app.drawing(); ++i) app.tick();   // снимок целого кадра
    if (!sim::savePng(shot)) { std::fprintf(stderr, "cannot write %s\n", shot.c_str()); return 1; }
    const auto& st = app.acquisition().stats();
    std::printf("records %u, scan gaps %u, late stops %u, lost %u, freq %.3f Hz\n", st.records, st.scanGaps,
                st.lateStops, st.lostRecords, double(app.measurement().freqMilliHz) / 1000);
    return 0;
}
int remoteMode(int port, const std::string& shot, bool realTime) {
    for (uint32_t i = 0; i < 65536; ++i) sim::fileArea[i] = uint8_t(i * 7 + (i >> 8));   // «осциллограммы стока»: не трогать
    if (!debugger::listen(uint16_t(port))) { std::fprintf(stderr, "cannot listen on %d\n", port); return 1; }
    bool alive = true;
    const uint64_t began = GetTickCount64(), from = hal::now();
    const auto ahead = [&] { return realTime && (hal::now() - from) / (hal::kCpuHz / 1000) > GetTickCount64() - began; };
    // Каждое ожидание ПК это 1 мс прибора. Если ПК ответил раньше, остаток пережидаем, иначе часы прибора убежали бы вперёд.
    sim::onIdle = [&] { do alive = alive && debugger::serve(1); while (alive && remoteBox.full && ahead()); };
    while (alive) {
        for (const uint64_t end = hal::now() + hal::kCpuHz / 2000; hal::now() < end;) {
            app.tick();
            remote::service(app, [](remote::Text& t) { t.add("board", "simulator"); });
        }
        alive = alive && debugger::serve(0);
        while (alive && ahead()) alive = debugger::serve(1);
    }
    return shot.empty() || sim::savePng(shot) ? 0 : 1;
}
int window() {
    SetProcessDPIAware();
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = HBRUSH(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"opendsopro";
    RegisterClassW(&wc);
    RECT r{0, 0, sim::kW * kScale, sim::kH * kScale + 3 * kBtnH};
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&r, style, FALSE);
    HWND h = CreateWindowW(wc.lpszClassName, L"", style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left,
                           r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (!h) return 1;
    choose(h, current);
    ShowWindow(h, SW_SHOW);
    for (;;) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) {
            if (m.message == WM_QUIT) return 0;
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        const DWORD t0 = GetTickCount();
        runMs(16);                                   // если ПК не успевает, время просто течёт медленнее
        InvalidateRect(h, nullptr, FALSE);
        const DWORD spent = GetTickCount() - t0;
        if (spent < 16) Sleep(16 - spent);
    }
}
}  // namespace

int main(int argc, char** argv) {
    sim::reset();                                    // иначе флеш была бы забита нулями
    std::string signal = "sine", gen, keys, shot;
    int port = 0;
    bool realTime = false;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (i + 1 >= argc) { std::fprintf(stderr, "no value for %s\n", argv[i]); return 2; }
        if (a == "--signal") signal = argv[++i];
        else if (a == "--gen") gen = argv[++i];
        else if (a == "--keys") keys = argv[++i];
        else if (a == "--shot") shot = argv[++i];
        else if (a == "--remote") port = std::atoi(argv[++i]);
        else if (a == "--realtime") realTime = std::atoi(argv[++i]) != 0;   // с --remote: часы прибора не обгоняют настоящие
        else if (a == "--battery") sim::batteryCode = std::atoi(argv[++i]);   // код АЦП, 2216...2341
        else if (a == "--charge") sim::charging = std::atoi(argv[++i]) != 0;
        else if (a == "--lose") sim::loseEvery = uint32_t(std::atoi(argv[++i]));
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); return 2; }
    }
    if (!sim::select(signal)) { std::fprintf(stderr, "unknown signal: %s\n", signal.c_str()); return 2; }
    for (size_t i = 0; i < sim::signals().size(); ++i) if (sim::signals()[i].name == signal) current = int(i);
    if (!gen.empty() && debugger::generate(gen.c_str()).rfind("0 ok", 0) != 0) { std::fprintf(stderr, "bad generator command: %s\n", gen.c_str()); return 2; }
    app.begin(kMinPeriod, kScanCost, kDrawSafe, true, kMinPeriod);
    if (port) return remoteMode(port, shot, realTime);
    return shot.empty() ? window() : headless(keys, shot);
}
