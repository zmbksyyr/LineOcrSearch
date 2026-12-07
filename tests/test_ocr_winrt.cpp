// test_ocr_winrt.cpp - 验证「模型不可用时自动降级到 Windows 原生 OCR」
// 做法：把数据目录里的模型临时改名，OcrInit 必然失败 -> 应切到 WinRT；
// 再用自绘文字窗口走一遍完整识别链路，确认能取到词、charX 覆盖正确。
#include "../src/common.h"
#include <objbase.h>
#include <cstdio>
#include <string>

static std::string U8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

static const wchar_t* kLines[] = {
    L"3.2.1 闭塞区段办理接发列车作业标准（试行）",
    L"第4.1条 车站值班员应确认区间空闲后方可办理闭塞。",
    L"本规则适用于全线各车站、区间及联络线的行车组织工作。",
    L"遇有施工、天窗或设备故障时，应按有关规定办理。",
    L"接发列车进路必须一次排通，禁止中途变更。",
};

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        RECT rc{};
        GetClientRect(h, &rc);
        FillRect(dc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(20, 20, 20));
        HFONT f = CreateFontW(-24, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                              DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        HGDIOBJ old = SelectObject(dc, f);
        for (int i = 0; i < 5; ++i) TextOutW(dc, 100, 30 + i * 34, kLines[i], (int)wcslen(kLines[i]));
        SelectObject(dc, old);
        DeleteObject(f);
        EndPaint(h, &ps);
        return 0;
    }
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static void Pump(int ms) {
    DWORD end = GetTickCount() + (DWORD)ms;
    MSG msg{};
    while (GetTickCount() < end) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg); DispatchMessageW(&msg);
        }
        Sleep(5);
    }
}

int main() {
    SetConsoleOutputCP(CP_UTF8);
    EnablePerMonitorDpi();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    DWORD sessionId = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) && sessionId == 0) {
        printf("SKIP: session 0 没有交互桌面\n");
        return 0;
    }
    HDESK desk = OpenInputDesktop(0, FALSE, DESKTOP_SWITCHDESKTOP);
    if (!desk) { printf("SKIP: 当前桌面不可截屏\n"); return 0; }
    CloseDesktop(desk);

    // 把模型目录临时改名，制造「模型不可用」
    std::wstring md = SubDirPath(cfgpaths::kModelDir);
    std::wstring hidden = md + L"_hidden_by_test";
    CreateDirectoryW(md.c_str(), nullptr);
    BOOL moved = MoveFileW(md.c_str(), hidden.c_str());

    std::wstring err;
    bool init = OcrInit(err);
    printf("OcrInit=%d info=[%s] err=[%s]\n", init ? 1 : 0,
           U8(OcrEngineInfo()).c_str(), U8(err).c_str());
    if (moved) MoveFileW(hidden.c_str(), md.c_str());

    int fails = 0;
    if (!init) {
        printf("FAIL: 模型缺失时没有降级成功\n");
        ++fails;
    } else if (OcrEngineInfo().find(L"系统 OCR") == std::wstring::npos) {
        printf("FAIL: 当前后端不是 WinRT\n");
        ++fails;
    }

    if (!fails) {
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"WinrtOcrTestWnd";
        wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
        RegisterClassExW(&wc);
        HWND h = CreateWindowExW(WS_EX_TOPMOST, L"WinrtOcrTestWnd", L"WinRT OCR 测试",
                                 WS_POPUP | WS_VISIBLE, 120, 120, 1100, 320,
                                 nullptr, nullptr, wc.hInstance, nullptr);
        ShowWindow(h, SW_SHOW); UpdateWindow(h); Pump(400);
        POINT org{0,0}; ClientToScreen(h, &org);

        const int probes[] = { 1, 2 };
        const wchar_t* need[] = { L"车站值班员", L"行车组织工作" };
        for (int k = 0; k < 2; ++k) {
            int line = probes[k];
            POINT pt{ org.x + 60, org.y + 30 + line * 34 + 12 };
            SetCursorPos(pt.x, pt.y); Pump(150);
            CapturedBgra cap;
            if (!CaptureBandRight(24, 800, 120, cap)) {
                printf("[probe %d] capture failed\n", k); ++fails; continue;
            }
            std::wstring t; std::vector<double> xs;
            int lt=0, lb=0, rej=0; float conf=-1.0f;
            bool ok = OcrRecognizeBgra(cap.px.data(), cap.w, cap.h, cap.mouseLocalX,
                                       cap.mouseLocalY, t, &lt, &lb, &xs, &rej, &conf);
            int mx = cap.mouseLocalX;
            WipeBytes(cap.px);
            if (!ok) { printf("[probe %d] ocr failed reject=%d\n", k, rej); ++fails; continue; }
            std::wstring seg = (xs.size() == t.size())
                ? TakeRightOfCursor(t, xs, (double)mx)
                : TakeRightOfCursor(t, std::vector<double>(), 0.0);
            printf("[probe %d] conf=%.3f raw=[%s]\n           seg=[%s]\n",
                   k, conf, U8(t).c_str(), U8(seg).c_str());
            if (seg.find(need[k]) == std::wstring::npos) ++fails;
            if (xs.size() != t.size()) ++fails;
        }
        DestroyWindow(h);
    }

    OcrShutdown();
    CoUninitialize();
    printf("%s: %d failure(s)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails ? 1 : 0;
}
