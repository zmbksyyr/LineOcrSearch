// ocr_winrt.cpp - Windows.Media.Ocr 原生 ABI 封装
//
// 为什么不用 C++/WinRT：项目用 zig c++ -target x86_64-windows-gnu 编译，
// MinGW 工具链没有 combase 导入库、也没有 cppwinrt 生成的头文件。
// 这里直接 LoadLibraryW("combase.dll") + GetProcAddress 取 WinRT 函数，
// 再用 IInspectable 的 vtable 手工调用接口，和探针验证过的路径一致。
//
// IInspectable vtable: 0=QueryInterface 1=AddRef 2=Release
//                     3=GetIids 4=GetRuntimeClassName 5=GetTrustLevel
// 业务方法从 index 6 开始。
#include "ocr_winrt.h"
#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <cstring>
#include <mutex>

typedef void* HSTRING;

// ---- 接口 IID（来自 Windows SDK 生成的 winrt 元数据）----
static const GUID IID_OcrEngineStatics      = {0x5BFFA85A,0x3384,0x3540,{0x99,0x40,0x69,0x91,0x20,0xD4,0x28,0xA8}};
static const GUID IID_SoftwareBitmapStatics = {0xDF0385DB,0x672F,0x4A9D,{0x80,0x6E,0xC2,0x44,0x2F,0x34,0x3E,0x86}};
static const GUID IID_BufferFactory         = {0x71AF914D,0xC10F,0x484B,{0xBC,0x50,0x14,0xBC,0x62,0x3B,0x3A,0x27}};
static const GUID IID_BufferByteAccess      = {0x905A0FEF,0xBC53,0x11DF,{0x8C,0x49,0x00,0x1E,0x4F,0xC6,0x86,0xDA}};
static const GUID IID_AsyncInfo             = {0x00000036,0x0000,0x0000,{0xC0,0x00,0x00,0x00,0x00,0x00,0x00,0x46}};

// BitmapPixelFormat::Bgra8 = 87，BitmapAlphaMode::Premultiplied = 0
static const int kBgra8 = 87;
static const int kAlphaPremultiplied = 0;

// ---- combase.dll 里的 WinRT 函数 ----
typedef HRESULT (WINAPI *PFN_RoInitialize)(int);
typedef void    (WINAPI *PFN_RoUninitialize)();
typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(HSTRING, const GUID&, void**);
typedef HRESULT (WINAPI *PFN_WindowsCreateString)(const wchar_t*, UINT32, HSTRING*);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(HSTRING);
typedef const wchar_t* (WINAPI *PFN_WindowsGetStringRawBuffer)(HSTRING, UINT32*);

static HMODULE g_combase = nullptr;
static PFN_RoInitialize              pRoInit = nullptr;
static PFN_RoUninitialize            pRoUninit = nullptr;
static PFN_RoGetActivationFactory    pGetFactory = nullptr;
static PFN_WindowsCreateString       pCreateStr = nullptr;
static PFN_WindowsDeleteString       pDeleteStr = nullptr;
static PFN_WindowsGetStringRawBuffer pGetBuf = nullptr;
static std::mutex g_apiMutex;

// 能力探测缓存：-1 未探测 / 0 不可用 / 1 可用
static int g_available = -1;
static std::wstring g_language;

static bool EnsureApi() {
    if (pGetFactory && pCreateStr && pDeleteStr && pGetBuf) return true;
    std::lock_guard<std::mutex> lock(g_apiMutex);
    if (pGetFactory && pCreateStr && pDeleteStr && pGetBuf) return true;
    HMODULE m = LoadLibraryW(L"combase.dll");
    if (!m) return false;
    pRoInit     = (PFN_RoInitialize)GetProcAddress(m, "RoInitialize");
    pRoUninit   = (PFN_RoUninitialize)GetProcAddress(m, "RoUninitialize");
    pGetFactory = (PFN_RoGetActivationFactory)GetProcAddress(m, "RoGetActivationFactory");
    pCreateStr  = (PFN_WindowsCreateString)GetProcAddress(m, "WindowsCreateString");
    pDeleteStr  = (PFN_WindowsDeleteString)GetProcAddress(m, "WindowsDeleteString");
    pGetBuf     = (PFN_WindowsGetStringRawBuffer)GetProcAddress(m, "WindowsGetStringRawBuffer");
    if (!pRoInit || !pRoUninit || !pGetFactory || !pCreateStr || !pDeleteStr || !pGetBuf) {
        FreeLibrary(m);
        return false;
    }
    g_combase = m;
    return true;
}

// ---- ABI 接口壳：全部用静态函数指针风格调用，显式传 this ----
struct inspectable_abi {
    void** vtbl;
    int32_t QI(const GUID& iid, void** out) const {
        return ((int32_t(__stdcall*)(void*, const GUID&, void**))vtbl[0])((void*)this, iid, out);
    }
    uint32_t AddRef() const { return ((uint32_t(__stdcall*)(void*))vtbl[1])((void*)this); }
    uint32_t Release() const { return ((uint32_t(__stdcall*)(void*))vtbl[2])((void*)this); }
};

// IOcrEngineStatics: 6=MaxImageDimension, 10=TryCreateFromUserProfileLanguages
struct engine_factory_abi : inspectable_abi {
    int32_t TryCreateFromUserProfileLanguages(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[10])((void*)this, out);
    }
};
// IOcrEngine: 6=RecognizeAsync, 7=RecognizerLanguage
struct engine_abi : inspectable_abi {
    int32_t RecognizeAsync(void* bmp, void** out) const {
        return ((int32_t(__stdcall*)(void*, void*, void**))vtbl[6])((void*)this, bmp, out);
    }
    int32_t RecognizerLanguage(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[7])((void*)this, out);
    }
};
// ISoftwareBitmapStatics: 6=Copy, 7=Convert, 8=ConvertWithAlpha,
//   9=CreateCopyFromBuffer, 10=CreateCopyWithAlphaFromBuffer
struct bmp_statics_abi : inspectable_abi {
    int32_t CreateCopyWithAlphaFromBuffer(void* buffer, int fmt, int w, int h,
                                          int alpha, void** out) const {
        return ((int32_t(__stdcall*)(void*, void*, int, int, int, int, void**))vtbl[10])
            ((void*)this, buffer, fmt, w, h, alpha, out);
    }
};
// IBufferFactory: 6=Create(capacity, out)
struct buffer_factory_abi : inspectable_abi {
    int32_t Create(uint32_t capacity, void** out) const {
        return ((int32_t(__stdcall*)(void*, uint32_t, void**))vtbl[6])((void*)this, capacity, out);
    }
};
// IBuffer: 6=Capacity, 7=Length, 8=put_Length
struct buffer_abi : inspectable_abi {
    int32_t PutLength(uint32_t n) const {
        return ((int32_t(__stdcall*)(void*, uint32_t))vtbl[8])((void*)this, n);
    }
};
// IBufferByteAccess（传统 COM 接口，不是 WinRT 接口）：3=Buffer(uint8_t**)
struct byte_access_abi {
    void** vtbl;
    int32_t Buffer(uint8_t** out) const {
        return ((int32_t(__stdcall*)(void*, uint8_t**))vtbl[3])((void*)this, out);
    }
    uint32_t Release() const { return ((uint32_t(__stdcall*)(void*))vtbl[2])((void*)this); }
};
// ISoftwareBitmap: 8=PixelWidth, 9=PixelHeight
struct bitmap_abi : inspectable_abi {
    int32_t Width(int32_t* v) const {
        return ((int32_t(__stdcall*)(void*, int32_t*))vtbl[8])((void*)this, v);
    }
};
// IAsyncInfo（从 IAsyncOperation QI 得到）：7=Status, 8=ErrorCode
struct async_info_abi : inspectable_abi {
    int32_t Status(int32_t* v) const {
        return ((int32_t(__stdcall*)(void*, int32_t*))vtbl[7])((void*)this, v);
    }
    int32_t ErrorCode(int32_t* v) const {
        return ((int32_t(__stdcall*)(void*, int32_t*))vtbl[8])((void*)this, v);
    }
};
// IAsyncOperation<IOcrResult>: 6=put_Completed 7=get_Completed 8=GetResults
struct async_op_abi : inspectable_abi {
    int32_t GetResults(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[8])((void*)this, out);
    }
};
// IVectorView<T>: 6=GetAt, 7=Size
struct vector_view_abi : inspectable_abi {
    int32_t GetAt(uint32_t i, void** out) const {
        return ((int32_t(__stdcall*)(void*, uint32_t, void**))vtbl[6])((void*)this, i, out);
    }
    int32_t Size(uint32_t* n) const {
        return ((int32_t(__stdcall*)(void*, uint32_t*))vtbl[7])((void*)this, n);
    }
};
// IOcrResult: 6=Lines, 8=Text
struct result_abi : inspectable_abi {
    int32_t Lines(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[6])((void*)this, out);
    }
};
// IOcrLine: 6=Words, 7=Text
struct line_abi : inspectable_abi {
    int32_t Words(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[6])((void*)this, out);
    }
    int32_t Text(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[7])((void*)this, out);
    }
};
// IOcrWord: 6=BoundingRect, 7=Text
struct word_abi : inspectable_abi {
    int32_t BoundingRect(float* xywh) const {
        // Windows.Foundation.Rect = 4 个 float：X Y Width Height
        return ((int32_t(__stdcall*)(void*, float*))vtbl[6])((void*)this, xywh);
    }
    int32_t Text(void** out) const {
        return ((int32_t(__stdcall*)(void*, void**))vtbl[7])((void*)this, out);
    }
};

struct FoundationRect { float X, Y, Width, Height; };

static std::wstring HstrToW(HSTRING h) {
    if (!h) return std::wstring();
    UINT32 n = 0;
    const wchar_t* p = pGetBuf(h, &n);
    return p ? std::wstring(p, n) : std::wstring();
}

static HRESULT Factory(const wchar_t* name, const GUID& iid, void** out) {
    HSTRING h = nullptr;
    HRESULT hr = pCreateStr(name, (UINT32)wcslen(name), &h);
    if (FAILED(hr)) return hr;
    hr = pGetFactory(h, iid, out);
    pDeleteStr(h);
    return hr;
}

// 当前线程初始化 WinRT。返回 true 表示可以调用 WinRT；
// owns=true 表示本函数做了初始化，调用方结束时必须 pRoUninit()。
static bool ThreadWinrtInit(bool& owns) {
    owns = false;
    // 工作线程已经 CoInitializeEx(MTA)，RoInitialize 会返回 S_FALSE（已初始化），
    // 这时不能由我们调用 RoUninitialize，否则会破坏调用方的 COM 状态。
    HRESULT hr = pRoInit(1);   // RO_INIT_MULTITHREADED
    if (hr == S_OK) { owns = true; return true; }
    if (hr == S_FALSE) return true;
    // RPC_E_CHANGED_MODE：线程已初始化为 STA。WinRT 在 STA 里也能用，
    // 但异步必须靠消息泵推进——轮询循环里已经每次都泵消息。
    if (hr == (HRESULT)0x80010106) return true;
    return false;
}

// 创建引擎，成功返回非空指针（调用方 Release）
static void* CreateEngine() {
    void* pFactory = nullptr;
    HRESULT hr = Factory(L"Windows.Media.Ocr.OcrEngine", IID_OcrEngineStatics, &pFactory);
    if (FAILED(hr) || !pFactory) return nullptr;
    void* pEngine = nullptr;
    hr = ((engine_factory_abi*)pFactory)->TryCreateFromUserProfileLanguages(&pEngine);
    ((inspectable_abi*)pFactory)->Release();
    return SUCCEEDED(hr) ? pEngine : nullptr;
}

bool OcrWinrtAvailable() {
    if (g_available >= 0) return g_available != 0;
    // EnsureApi 内部自己加锁，必须在持有 g_apiMutex 之前调用，避免自锁。
    if (!EnsureApi()) { g_available = 0; return false; }
    std::lock_guard<std::mutex> lock(g_apiMutex);
    if (g_available >= 0) return g_available != 0;

    bool owns = false;
    if (!ThreadWinrtInit(owns)) { g_available = 0; return false; }
    void* pEngine = CreateEngine();
    if (pEngine) {
        void* hLang = nullptr;
        if (SUCCEEDED(((engine_abi*)pEngine)->RecognizerLanguage(&hLang)) && hLang) {
            g_language = HstrToW((HSTRING)hLang);
            pDeleteStr((HSTRING)hLang);
        }
        ((inspectable_abi*)pEngine)->Release();
        g_available = 1;
    } else {
        g_available = 0;
    }
    if (owns) pRoUninit();
    return g_available != 0;
}

std::wstring OcrWinrtLanguage() {
    OcrWinrtAvailable();
    return g_language;
}

void OcrWinrtShutdown() {
    std::lock_guard<std::mutex> lock(g_apiMutex);
    if (g_combase) {
        FreeLibrary(g_combase);
        g_combase = nullptr;
    }
    pRoInit = nullptr;
    pRoUninit = nullptr;
    pGetFactory = nullptr;
    pCreateStr = nullptr;
    pDeleteStr = nullptr;
    pGetBuf = nullptr;
    // 能力缓存保留：系统是否支持不会在一次进程运行期间改变
}

// 把 BGRA 包装成 SoftwareBitmap。
// GetDIBits/截屏拿到的 BGRA alpha 常常是 0，OCR 会当透明图忽略；
// 这里统一把 alpha 置 255（Premultiplied 且不透明时 RGB 不需要预乘）。
// CreateCopyWithAlphaFromBuffer 会复制 buffer 内容，所以中间对象可立即释放。
static void* CopyBitmap(const unsigned char* bgra, int w, int h) {
    // 为简化引用管理，本函数独占所有中间对象，成功时只返回 bitmap。
    void* pBufFactory = nullptr;
    HRESULT hr = Factory(L"Windows.Storage.Streams.Buffer", IID_BufferFactory, &pBufFactory);
    if (FAILED(hr) || !pBufFactory) return nullptr;

    const size_t bytes = (size_t)w * (size_t)h * 4;
    void* pBuf = nullptr;
    hr = ((buffer_factory_abi*)pBufFactory)->Create((uint32_t)bytes, &pBuf);
    ((inspectable_abi*)pBufFactory)->Release();
    if (FAILED(hr) || !pBuf) return nullptr;
    ((buffer_abi*)pBuf)->PutLength((uint32_t)bytes);

    void* pAccess = nullptr;
    hr = ((inspectable_abi*)pBuf)->QI(IID_BufferByteAccess, &pAccess);
    if (FAILED(hr) || !pAccess) { ((inspectable_abi*)pBuf)->Release(); return nullptr; }
    uint8_t* dst = nullptr;
    hr = ((byte_access_abi*)pAccess)->Buffer(&dst);
    ((byte_access_abi*)pAccess)->Release();
    if (FAILED(hr) || !dst) { ((inspectable_abi*)pBuf)->Release(); return nullptr; }
    memcpy(dst, bgra, bytes);
    for (size_t i = 3; i < bytes; i += 4) dst[i] = 255;

    void* pStatics = nullptr;
    hr = Factory(L"Windows.Graphics.Imaging.SoftwareBitmap", IID_SoftwareBitmapStatics, &pStatics);
    if (FAILED(hr) || !pStatics) { ((inspectable_abi*)pBuf)->Release(); return nullptr; }
    void* pBmp = nullptr;
    hr = ((bmp_statics_abi*)pStatics)->CreateCopyWithAlphaFromBuffer(
        pBuf, kBgra8, w, h, kAlphaPremultiplied, &pBmp);
    ((inspectable_abi*)pStatics)->Release();
    ((inspectable_abi*)pBuf)->Release();
    return SUCCEEDED(hr) ? pBmp : nullptr;
}

bool OcrWinrtRecognize(const unsigned char* bgra, int w, int h,
                       std::vector<WinrtOcrLine>& lines) {
    lines.clear();
    if (!EnsureApi() || !bgra || w <= 0 || h <= 0) return false;
    bool owns = false;
    if (!ThreadWinrtInit(owns)) return false;

    void* pEngine = CreateEngine();
    if (!pEngine) { if (owns) pRoUninit(); return false; }
    void* pBmp = CopyBitmap(bgra, w, h);
    if (!pBmp) { ((inspectable_abi*)pEngine)->Release(); if (owns) pRoUninit(); return false; }

    void* pAsync = nullptr;
    HRESULT hr = ((engine_abi*)pEngine)->RecognizeAsync(pBmp, &pAsync);
    bool ok = false;
    if (FAILED(hr) || !pAsync) goto cleanup;

    {
        void* pInfo = nullptr;
        if (SUCCEEDED(((inspectable_abi*)pAsync)->QI(IID_AsyncInfo, &pInfo)) && pInfo) {
            int32_t status = 0;
            for (int i = 0; i < 600; ++i) {
                MSG msg;
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                ((async_info_abi*)pInfo)->Status(&status);
                if (status != 0) break;
                Sleep(10);
            }
            ((inspectable_abi*)pInfo)->Release();
            if (status != 1) goto cleanup;   // 1 = Completed
        }
    }

    {
        void* pResult = nullptr;
        hr = ((async_op_abi*)pAsync)->GetResults(&pResult);
        if (FAILED(hr) || !pResult) goto cleanup;

        void* pLines = nullptr;
        if (SUCCEEDED(((result_abi*)pResult)->Lines(&pLines)) && pLines) {
            auto* lv = (vector_view_abi*)pLines;
            uint32_t n = 0;
            lv->Size(&n);
            for (uint32_t i = 0; i < n; ++i) {
                void* pLine = nullptr;
                if (FAILED(lv->GetAt(i, &pLine)) || !pLine) continue;
                WinrtOcrLine ln;
                void* hLt = nullptr;
                if (SUCCEEDED(((line_abi*)pLine)->Text(&hLt)) && hLt) {
                    ln.text = HstrToW((HSTRING)hLt);
                    pDeleteStr((HSTRING)hLt);
                }
                void* pWords = nullptr;
                if (SUCCEEDED(((line_abi*)pLine)->Words(&pWords)) && pWords) {
                    auto* wv = (vector_view_abi*)pWords;
                    uint32_t wn = 0;
                    wv->Size(&wn);
                    float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                    for (uint32_t j = 0; j < wn; ++j) {
                        void* pWord = nullptr;
                        if (FAILED(wv->GetAt(j, &pWord)) || !pWord) continue;
                        WinrtOcrWord wd;
                        FoundationRect r{};
                        ((word_abi*)pWord)->BoundingRect((float*)&r);
                        wd.x = r.X; wd.y = r.Y; wd.w = r.Width; wd.h = r.Height;
                        void* hWt = nullptr;
                        if (SUCCEEDED(((word_abi*)pWord)->Text(&hWt)) && hWt) {
                            wd.text = HstrToW((HSTRING)hWt);
                            pDeleteStr((HSTRING)hWt);
                        }
                        if (wd.x < minX) minX = wd.x;
                        if (wd.y < minY) minY = wd.y;
                        if (wd.x + wd.w > maxX) maxX = wd.x + wd.w;
                        if (wd.y + wd.h > maxY) maxY = wd.y + wd.h;
                        ln.words.push_back(wd);
                        ((inspectable_abi*)pWord)->Release();
                    }
                    if (!ln.words.empty()) {
                        ln.x = minX; ln.y = minY;
                        ln.w = maxX - minX; ln.h = maxY - minY;
                    }
                    ((inspectable_abi*)pWords)->Release();
                }
                if (!ln.text.empty() || !ln.words.empty()) lines.push_back(ln);
                ((inspectable_abi*)pLine)->Release();
            }
            ((inspectable_abi*)pLines)->Release();
        }
        ((inspectable_abi*)pResult)->Release();
        ok = true;
    }

cleanup:
    if (pAsync) ((inspectable_abi*)pAsync)->Release();
    ((inspectable_abi*)pBmp)->Release();
    ((inspectable_abi*)pEngine)->Release();
    if (owns) pRoUninit();
    return ok;
}
