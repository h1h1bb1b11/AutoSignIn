// 截图工具：shot.exe <window_class_or_title> <out.png> [client]
// 默认整窗 PrintWindow(PW_RENDERFULLCONTENT)
#include <windows.h>
#include <gdiplus.h>
#include <cstdio>
#include <cstring>
#include <vector>
#pragma comment(lib, "gdiplus")
#ifndef PW_RENDERFULLCONTENT
#define PW_RENDERFULLCONTENT 0x00000002
#endif

static int GetEncoder(const wchar_t* mime, CLSID* clsid) {
  UINT n = 0, sz = 0;
  Gdiplus::GetImageEncodersSize(&n, &sz);
  std::vector<char> buf(sz);
  Gdiplus::GetImageEncoders(n, sz, (Gdiplus::ImageCodecInfo*)buf.data());
  for (UINT i = 0; i < n; ++i) {
    auto& e = ((Gdiplus::ImageCodecInfo*)buf.data())[i];
    if (wcscmp(e.MimeType, mime) == 0) { *clsid = e.Clsid; return 0; }
  }
  return -1;
}

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) { wprintf(L"usage: shot.exe <class|title> <out.png> [click]\n"); return 1; }
  SetProcessDPIAware();
  HWND h = FindWindowW(argv[1], NULL);
  if (!h) h = FindWindowW(NULL, argv[1]);
  if (!h) { wprintf(L"window not found: %ls\n", argv[1]); return 2; }
  // 可选模式：click=最快过期明细 / chart=点「积分走势图」按钮
  if (argc > 3 && (wcscmp(argv[3], L"click") == 0 || wcscmp(argv[3], L"chart") == 0)) {
    if (wcscmp(argv[3], L"chart") == 0) {
      HWND btn = FindWindowExW(h, NULL, L"Button", L"积分走势图");
      if (btn) {
        PostMessageW(btn, BM_CLICK, 0, 0);
        Sleep(800);
      } else {
        wprintf(L"chart button not found\n");
        fflush(stdout);
      }
    } else {
    struct FindCtx { HWND first, second; int t1, t2; int total; } ctx = { NULL, NULL, 1 << 30, 1 << 30, 0 };
    EnumChildWindows(h, [](HWND c, LPARAM lp) -> BOOL {
      FindCtx* p = (FindCtx*)lp;
      p->total++;
      wchar_t cn[64] = L"";
      GetClassNameW(c, cn, 64);
      wprintf(L"child %p class=%ls top=%d\n", (void*)c, cn, [&]{ RECT cr; GetWindowRect(c, &cr); return cr.top; }());
      if (_wcsicmp(cn, L"Static") != 0) return TRUE;
      RECT cr;
      GetWindowRect(c, &cr);
      if (cr.top < p->t1)      { p->t2 = p->t1; p->second = p->first; p->t1 = cr.top; p->first = c; }
      else if (cr.top < p->t2) { p->t2 = cr.top; p->second = c; }
      return TRUE;
    }, (LPARAM)&ctx);
    wprintf(L"total children=%d\n", ctx.total);
    HWND target = ctx.second ? ctx.second : ctx.first;
    if (target) {
      wprintf(L"post STN_CLICKED to %p (top=%d)\n", (void*)target, ctx.t2);
      fflush(stdout);
      PostMessageW(h, WM_COMMAND, MAKEWPARAM(0, STN_CLICKED), (LPARAM)target);
      Sleep(800);
    } else {
      wprintf(L"no STATIC child found\n");
      fflush(stdout);
    }
    }
  }
  RECT r;
  GetWindowRect(h, &r);
  int w = r.right - r.left, hh = r.bottom - r.top;
  wprintf(L"hwnd=%p size=%dx%d\n", (void*)h, w, hh);
  Gdiplus::GdiplusStartupInput si;
  ULONG_PTR tok;
  Gdiplus::GdiplusStartup(&tok, &si, NULL);
  HBITMAP hb = CreateCompatibleBitmap(GetDC(NULL), w, hh);
  HDC mdc = CreateCompatibleDC(GetDC(NULL));
  SelectObject(mdc, hb);
  PrintWindow(h, mdc, PW_RENDERFULLCONTENT);
  Gdiplus::Bitmap bmp(hb, NULL);
  CLSID cls;
  GetEncoder(L"image/png", &cls);
  bmp.Save(argv[2], &cls, NULL);
  wprintf(L"saved %ls\n", argv[2]);
  fflush(stdout);
  delete &bmp;
  Gdiplus::GdiplusShutdown(tok);
  return 0;
}
