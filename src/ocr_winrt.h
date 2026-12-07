// ocr_winrt.h - Windows 原生 OCR（Windows.Media.Ocr）底层封装
// 只依赖 Win32 + WinRT 原生 ABI，不依赖 C++/WinRT / winmd / 导入库；
// combase.dll 里的 WinRT 函数运行时动态取，适配 zig c++ 的 MinGW 工具链。
#pragma once
#include <string>
#include <vector>

// 一个识别出来的词及其在图像里的矩形（像素，与传入的 BGRA 同一坐标系）
struct WinrtOcrWord {
    std::wstring text;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};
struct WinrtOcrLine {
    std::wstring text;
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;   // 由 words 的并集算出
    std::vector<WinrtOcrWord> words;
};

// 进程级能力探测（结果缓存）：能否加载 WinRT 运行时并创建中文 OCR 引擎
bool         OcrWinrtAvailable();
// 探测到的识别语言（如 zh-Hans-CN），空串表示未知
std::wstring OcrWinrtLanguage();
// 释放 combase.dll；进程退出前调用即可，不调用也不影响正确性
void         OcrWinrtShutdown();
// 整图识别；bgra 为自上而下的 BGRA（与 CapturedBgra.px 一致）。
// 每次调用自带 COM 初始化/撤销，线程自包含，不持有跨线程的 WinRT 对象。
bool         OcrWinrtRecognize(const unsigned char* bgra, int w, int h,
                               std::vector<WinrtOcrLine>& lines);
