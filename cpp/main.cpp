// AutoSignIn —— Trae / WorkBuddy 每日自动签到（Win32 GUI，仅用系统 API，无第三方依赖）
//
// 构建：build.bat（需要 g++ / MinGW-w64）
// 运行：双击 AutoSignIn.exe 打开小窗口；每天 20:00、22:00 各自动尝试一次（时间可在界面改）
// 自检：AutoSignIn.exe --check   在当前控制台跑一次并打印各站点的结果
//
// Trae 取凭证：扫描 Trae 进程的本地监听端口 -> 找到扩展宿主的 Node inspector ->
//   WebSocket 执行官方命令 icube.cloudide.getByteCloudToken -> 得到 JWT ->
//   调用 api.trae.cn 的 ug/checkin_credits 接口
//
// WorkBuddy 取凭证：以 ELECTRON_RUN_AS_NODE 启动 WorkBuddy.exe，用它的原生绑定
//   拿到 atRestSecretKey，解开本地 $wbEncrypted 信封得到 accessToken ->
//   调用 www.workbuddy.cn 的 meter 签到接口

#define WIN32_LEAN_AND_MEAN
#define _WIN32_WINNT 0x0A00
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <iphlpapi.h>
#include <tlhelp32.h>
#include <shellapi.h>

#include <string>
#include <vector>
#include <mutex>
#include <algorithm>
#include <cwchar>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cctype>

// ---------------------------------------------------------------- 常量

static const wchar_t* kStatusPath = L"/trae/api/v2/ug/checkin_credits/status";
static const wchar_t* kClaimPath  = L"/trae/api/v2/ug/checkin_credits/claim";
static const wchar_t* kApiHost    = L"api.trae.cn";
static const char*    kReqBody    = "{\"req_source\":1}";

static const int kSlotCount = 2;
static int g_slots[kSlotCount] = { 20, 22 };    // 每天自动尝试的时间点，可改（config.ini 或界面）

// ---------------------------------------------------------------- 全局 UI 状态

static HWND g_hwnd = NULL;
static HWND g_hStatus = NULL, g_hCredit = NULL;              // Trae 一行
static HWND g_hWbStatus = NULL, g_hWbCredit = NULL;          // WorkBuddy 一行
static HWND g_hBuddyStatus = NULL, g_hBuddyCredit = NULL;    // Buddy 旅行一行
static HWND g_hLgStatus = NULL, g_hLgCredit = NULL;          // 洛谷打卡一行
static HWND g_hDetail = NULL, g_hNext = NULL;
static HWND g_hBtnTrae = NULL, g_hBtnWb = NULL, g_hBtnLg = NULL, g_hBtnBuddy = NULL, g_hBtnLog = NULL;
static HWND g_hBtnQuery = NULL;
static HWND g_hEdit1 = NULL, g_hEdit2 = NULL, g_hSave = NULL, g_hNote = NULL;
static NOTIFYICONDATAW g_nid = {};
static HFONT g_fontTitle = NULL, g_fontStatus = NULL, g_fontBody = NULL, g_fontLabel = NULL;
static HBRUSH g_bgBrush = NULL;

static std::mutex g_mtx;
static std::wstring g_statusText = L"等待首次尝试…";
static std::wstring g_creditText = L"今日积分：未获取";
static std::wstring g_wbStatusText = L"等待首次尝试…";
static std::wstring g_wbCreditText = L"今日积分：未获取";
static std::wstring g_buddyStatusText = L"等待首次尝试…";
static std::wstring g_buddyCreditText = L"伙伴：未获取";
static std::wstring g_lgStatusText = L"等待首次尝试…";
static std::wstring g_lgCreditText = L"Cookie：未填写";
static std::wstring g_detailText = L"";
static COLORREF g_statusColor = RGB(110, 110, 110);
static COLORREF g_wbColor = RGB(110, 110, 110);
static COLORREF g_buddyColor = RGB(110, 110, 110);
static COLORREF g_lgColor = RGB(110, 110, 110);
static bool g_buddyTraveling = false;    // 伙伴正在旅行
static bool g_buddyLimit = false;        // 今日已派过
static int g_buddyDayKey = 0;            // 上面两个状态属于哪一天，跨天自动作废

// ---- 积分监控：每 15 分钟采样 Trae / WorkBuddy 余额并记录到 credit_history.csv ----
static HWND g_hExpire = NULL, g_hUsage = NULL, g_hBtnChart = NULL;
static std::wstring g_expireText = L"积分监控：等待首次采样…";
static std::wstring g_usageText = L"";
static COLORREF g_expireColor = RGB(110, 110, 110);
static volatile LONG g_sampleBusy = 0;
static ULONGLONG g_nextTraeTick = 0;     // Trae 下一次查询时间（0 = 启动后立即查）
static ULONGLONG g_nextWbTick = 0;       // WorkBuddy 下一次查询时间（独立随机）
static bool g_warnedTrae = false;        // 本轮登录失效已提醒过，成功采样后复位
static bool g_warnedWb = false;

struct ExpireItem {
  std::wstring name;
  double remain = 0, limit = 0;
  long long expireSec = 0;   // Unix 秒
};
struct CreditSample {
  SYSTEMTIME t{};
  double traeBalance = 0, traeQuota = 0, traeExpiring = 0;
  long long traeExpireMs = 0;   // 0 = 无到期信息
  long wbCredits = 0;
  long long wbEndMs = 0;
  double wbRemain = 0;          // WorkBuddy 真实剩余（get-user-resource-summary TotalCredits）
  double wbBenefitRemain = 0;   // 平台奖励分组剩余
  long long wbExpireMs = 0;     // 最早一条有效期内积分包的到期时间
  std::vector<ExpireItem> traePacks;   // 按到期时间升序的前 5 条（采样时填充）
  std::vector<ExpireItem> wbPacks;     // WorkBuddy 有效期内前 5 条（采样时填充）
};
static std::wstring g_authWarnText;      // 弹窗内容（由 g_mtx 保护）
static std::vector<CreditSample> g_samples;   // 由 g_mtx 保护
static std::vector<ExpireItem> g_traePacks;   // 最近一次采样里的到期明细（由 g_mtx 保护）
static std::vector<ExpireItem> g_wbPacks;     // WorkBuddy 有效期内前 5 条（由 g_mtx 保护）

#define WM_APP_AUTHWARN (WM_APP + 4)
#define ID_CHART 1007
#define ID_QUERY 1008

// ---- DPI：屏幕缩放（125%/150%）下按原生分辨率渲染 ----
// 不声明 DPI 感知时 Windows 会把整窗位图拉伸，文字就会发糊。
static double g_scale = 1.0;                    // wWinMain 里按系统 DPI 初始化
static int S(int v) { return (int)(v * g_scale + 0.5); }
static int FS(int h) { return -(int)((-h) * g_scale + 0.5); }   // 字号高度（负像素）

static int g_doneDayKey[kSlotCount] = { 0, 0 };

#define WM_APP_REFRESH (WM_APP + 1)
#define WM_TRAY        (WM_APP + 2)
#define WM_APP_SHOW    (WM_APP + 3)
#define ID_RUN  1001
#define ID_LOG  1002
#define ID_SAVE 1003
#define ID_RUN_WB 1004
#define ID_RUN_BUDDY 1005
#define ID_RUN_LG 1006
#define ID_DLG_EDIT 4001
#define ID_DLG_SAVE 4002
#define ID_DLG_CANCEL 4003
#define ID_DLG_OPEN 4004
#define ID_EDIT1 2001
#define ID_EDIT2 2002
#define ID_TRAY_SHOW 3001
#define ID_TRAY_RUN  3002
#define ID_TRAY_EXIT 3003
#define IDI_APP      101    // 见 icon.rc（绿色对勾图标）

// ---------------------------------------------------------------- 字符串/文件工具

static std::wstring Utf8ToWide(const std::string& s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0);
  std::wstring w(n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}

static std::string WideToUtf8(const std::wstring& s) {
  if (s.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), NULL, 0, NULL, NULL);
  std::string a(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &a[0], n, NULL, NULL);
  return a;
}

static std::wstring ExeDir() {
  wchar_t buf[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, buf, MAX_PATH * 2);
  std::wstring p(buf, n);
  size_t s = p.find_last_of(L"\\/");
  return (s == std::wstring::npos) ? L"." : p.substr(0, s);
}

static std::string ReadFileBytes(const std::wstring& path) {
  FILE* f = _wfopen(path.c_str(), L"rb");
  if (!f) return "";
  std::string out;
  char buf[8192];
  size_t got;
  while ((got = fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, got);
  fclose(f);
  return out;
}

static bool WriteFileBytes(const std::wstring& path, const std::string& data) {
  FILE* f = _wfopen(path.c_str(), L"wb");
  if (!f) return false;
  fwrite(data.data(), 1, data.size(), f);
  fclose(f);
  return true;
}

// ---------------------------------------------------------------- 签到时间配置（config.ini）

static std::wstring ScheduleConfigPath() {
  return ExeDir() + L"\\config.ini";
}

static int HourFromConfig(const std::string& data, const std::string& key, int def) {
  size_t p = data.find(key + "=");
  if (p == std::string::npos) return def;
  p += key.size() + 1;
  while (p < data.size() && (data[p] == ' ' || data[p] == '\t')) ++p;
  int v = atoi(data.c_str() + p);
  return (v >= 0 && v <= 23) ? v : def;
}

static void SaveSchedule() {
  char buf[256];
  snprintf(buf, sizeof(buf),
           "# Trae 每日自动签到时间（0-23 点，可改）\r\n"
           "hour1=%d\r\n"
           "hour2=%d\r\n",
           g_slots[0], g_slots[1]);
  WriteFileBytes(ScheduleConfigPath(), std::string(buf));
}

static void LoadSchedule() {
  std::string data = ReadFileBytes(ScheduleConfigPath());
  if (data.empty()) {
    SaveSchedule();     // 首次运行写出默认值，方便用户直接改文件
    return;
  }
  g_slots[0] = HourFromConfig(data, "hour1", g_slots[0]);
  g_slots[1] = HourFromConfig(data, "hour2", g_slots[1]);
}

static void LogLine(const std::wstring& msg) {
  SYSTEMTIME st;
  GetLocalTime(&st);
  wchar_t name[32], stamp[64];
  swprintf(name, 32, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
  swprintf(stamp, 64, L"[%04d-%02d-%02d %02d:%02d:%02d] ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

  std::wstring dir = ExeDir() + L"\\logs";
  CreateDirectoryW(dir.c_str(), NULL);
  std::string line = WideToUtf8(std::wstring(stamp) + msg) + "\r\n";

  FILE* f = _wfopen((dir + L"\\" + name + L".log").c_str(), L"ab");
  if (f) { fwrite(line.data(), 1, line.size(), f); fclose(f); }
}

// ---------------------------------------------------------------- 极简 JSON 读取

static size_t SkipWs(const std::string& s, size_t p) {
  while (p < s.size() && (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n')) ++p;
  return p;
}

static void AppendUtf8(std::string& out, unsigned cp) {
  if (cp < 0x80) out += (char)cp;
  else if (cp < 0x800) {
    out += (char)(0xC0 | (cp >> 6));
    out += (char)(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += (char)(0xE0 | (cp >> 12));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  } else {
    out += (char)(0xF0 | (cp >> 18));
    out += (char)(0x80 | ((cp >> 12) & 0x3F));
    out += (char)(0x80 | ((cp >> 6) & 0x3F));
    out += (char)(0x80 | (cp & 0x3F));
  }
}

// pos 必须是双引号的位置
static bool ReadJsonStringAt(const std::string& s, size_t p, std::string& out) {
  if (p >= s.size() || s[p] != '"') return false;
  out.clear();
  ++p;
  while (p < s.size()) {
    char c = s[p++];
    if (c == '"') return true;
    if (c != '\\') { out += c; continue; }
    if (p >= s.size()) return false;
    char e = s[p++];
    switch (e) {
      case '"':  out += '"';  break;
      case '\\': out += '\\'; break;
      case '/':  out += '/';  break;
      case 'b':  out += '\b'; break;
      case 'f':  out += '\f'; break;
      case 'n':  out += '\n'; break;
      case 'r':  out += '\r'; break;
      case 't':  out += '\t'; break;
      case 'u': {
        if (p + 4 > s.size()) return false;
        unsigned cp = (unsigned)strtoul(s.substr(p, 4).c_str(), NULL, 16);
        p += 4;
        if (cp >= 0xD800 && cp <= 0xDBFF && p + 6 <= s.size() && s[p] == '\\' && s[p + 1] == 'u') {
          unsigned lo = (unsigned)strtoul(s.substr(p + 2, 4).c_str(), NULL, 16);
          p += 6;
          cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        }
        AppendUtf8(out, cp);
        break;
      }
      default: out += e; break;
    }
  }
  return false;
}

static bool JsonField(const std::string& s, const std::string& key, size_t& valuePos) {
  std::string pat = "\"" + key + "\"";
  size_t p = s.find(pat);
  if (p == std::string::npos) return false;
  p = s.find(':', p + pat.size());
  if (p == std::string::npos) return false;
  valuePos = SkipWs(s, p + 1);
  return true;
}

static bool JsonLong(const std::string& s, const std::string& key, long& v) {
  size_t p;
  if (!JsonField(s, key, p)) return false;
  size_t e = p;
  if (e < s.size() && s[e] == '-') ++e;
  size_t digits = e;
  while (e < s.size() && isdigit((unsigned char)s[e])) ++e;
  if (e == digits) return false;
  v = strtol(s.substr(p, e - p).c_str(), NULL, 10);
  return true;
}

static bool JsonDouble(const std::string& s, const std::string& key, double& v) {
  size_t p;
  if (!JsonField(s, key, p)) return false;
  char* end = NULL;
  double d = strtod(s.c_str() + p, &end);
  if (end == s.c_str() + p) return false;
  v = d;
  return true;
}

// 取 key 对应的 JSON 数组，把数组里每个顶层对象切成字符串（只支持扁平对象）
static bool JsonArrayObjects(const std::string& s, const std::string& key,
                             std::vector<std::string>& objs) {
  objs.clear();
  size_t p;
  if (!JsonField(s, key, p)) return false;
  if (p >= s.size() || s[p] != '[') return false;
  size_t end = p + 1;
  int depth = 1;
  bool inStr = false;
  while (end < s.size() && depth > 0) {
    char c = s[end];
    if (inStr) {
      if (c == '\\') ++end;
      else if (c == '"') inStr = false;
    } else {
      if (c == '"') inStr = true;
      else if (c == '[') ++depth;
      else if (c == ']') --depth;
    }
    ++end;
  }
  if (depth != 0) return false;
  std::string arr = s.substr(p + 1, end - p - 2);
  // 切顶层对象
  size_t i = 0;
  while (i < arr.size()) {
    while (i < arr.size() && arr[i] != '{') ++i;
    if (i >= arr.size()) break;
    size_t start = i;
    int d2 = 0; bool inStr2 = false;
    while (i < arr.size()) {
      char c = arr[i];
      if (inStr2) {
        if (c == '\\') ++i;
        else if (c == '"') inStr2 = false;
      } else {
        if (c == '"') inStr2 = true;
        else if (c == '{') ++d2;
        else if (c == '}') { --d2; if (d2 == 0) { ++i; break; } }
      }
      ++i;
    }
    objs.push_back(arr.substr(start, i - start));
  }
  return true;
}

static bool JsonLL(const std::string& s, const std::string& key, long long& v) {
  size_t p;
  if (!JsonField(s, key, p)) return false;
  size_t e = p;
  if (e < s.size() && s[e] == '-') ++e;
  size_t digits = e;
  while (e < s.size() && isdigit((unsigned char)s[e])) ++e;
  if (e == digits) return false;
  v = _strtoui64(s.substr(p, e - p).c_str(), NULL, 10);
  return true;
}

static bool JsonBool(const std::string& s, const std::string& key, bool& v) {
  size_t p;
  if (!JsonField(s, key, p)) return false;
  if (s.compare(p, 4, "true") == 0)  { v = true;  return true; }
  if (s.compare(p, 5, "false") == 0) { v = false; return true; }
  return false;
}

static bool JsonString(const std::string& s, const std::string& key, std::string& v) {
  size_t p;
  if (!JsonField(s, key, p)) return false;
  return ReadJsonStringAt(s, p, v);
}

// WorkBuddy 计费接口喜欢把数字塞成字符串（"2994.60000008"），两种形态都接
static bool JsonAnyDouble(const std::string& s, const std::string& key, double& v) {
  if (JsonDouble(s, key, v)) return true;
  std::string t;
  if (JsonString(s, key, t) && !t.empty()) {
    char* end = NULL;
    double d = strtod(t.c_str(), &end);
    if (end != t.c_str()) { v = d; return true; }
  }
  return false;
}

static std::string JsonEscape(const std::string& in) {
  std::string out;
  for (char c : in) {
    switch (c) {
      case '"':  out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n";  break;
      case '\r': out += "\\r";  break;
      case '\t': out += "\\t";  break;
      default:   out += c;      break;
    }
  }
  return out;
}

static std::string StripSpaces(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (char c : s) {
    if (c != ' ' && c != '\r' && c != '\n' && c != '\t') out += c;
  }
  return out;
}

// ---------------------------------------------------------------- 进程与端口

static std::vector<DWORD> TraePids() {
  std::vector<DWORD> pids;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return pids;
  PROCESSENTRY32W pe;
  pe.dwSize = sizeof(pe);
  if (Process32FirstW(snap, &pe)) {
    do {
      std::wstring name = pe.szExeFile;
      if (name == L"Trae CN.exe" || name == L"Trae.exe") pids.push_back(pe.th32ProcessID);
    } while (Process32NextW(snap, &pe));
  }
  CloseHandle(snap);
  return pids;
}

static std::vector<USHORT> ListeningPortsOf(const std::vector<DWORD>& pids) {
  std::vector<USHORT> ports;
  DWORD size = 0;
  GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
  if (size == 0) return ports;
  std::vector<BYTE> buf(size);
  PMIB_TCPTABLE_OWNER_PID tbl = (PMIB_TCPTABLE_OWNER_PID)buf.data();
  if (GetExtendedTcpTable(tbl, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return ports;

  for (DWORD i = 0; i < tbl->dwNumEntries; ++i) {
    const MIB_TCPROW_OWNER_PID& row = tbl->table[i];
    bool owned = false;
    for (DWORD pid : pids) {
      if (pid == row.dwOwningPid) { owned = true; break; }
    }
    if (!owned) continue;
    USHORT port = (USHORT)(((row.dwLocalPort & 0xFF) << 8) | ((row.dwLocalPort >> 8) & 0xFF));
    bool dup = false;
    for (USHORT p : ports) {
      if (p == port) { dup = true; break; }
    }
    if (!dup) ports.push_back(port);
  }
  return ports;
}

// ---------------------------------------------------------------- WinHTTP

static HINTERNET OpenSession(bool noProxy) {
  HINTERNET h = WinHttpOpen(L"AutoSignIn/1.0",
                            noProxy ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (h) WinHttpSetTimeouts(h, 5000, 5000, 5000, 20000);
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
  if (!noProxy) {
    DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
    WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
  }
#endif
  return h;
}

static bool ReadAll(HINTERNET hReq, std::string& out) {
  for (;;) {
    DWORD avail = 0;
    if (!WinHttpQueryDataAvailable(hReq, &avail)) return false;
    if (avail == 0) return true;
    std::string chunk(avail, '\0');
    DWORD got = 0;
    if (!WinHttpReadData(hReq, &chunk[0], avail, &got)) return false;
    chunk.resize(got);
    out += chunk;
  }
}

static bool HttpGetText(const wchar_t* host, INTERNET_PORT port, const std::wstring& path, std::string& body) {
  HINTERNET hs = OpenSession(true);
  if (!hs) return false;
  bool ok = false;
  HINTERNET hc = WinHttpConnect(hs, host, port, 0);
  if (hc) {
    HINTERNET hr = WinHttpOpenRequest(hc, L"GET", path.c_str(), NULL,
                                      WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
    if (hr) {
      if (WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
          WinHttpReceiveResponse(hr, NULL)) {
        ok = ReadAll(hr, body);
      }
      WinHttpCloseHandle(hr);
    }
    WinHttpCloseHandle(hc);
  }
  WinHttpCloseHandle(hs);
  return ok;
}

struct HttpResult {
  bool ok = false;
  DWORD status = 0;
  std::string body;
  std::wstring error;
};

static HttpResult HttpVerb(const wchar_t* verb, const std::wstring& host, const std::wstring& path,
                           const std::wstring& headers, const std::string& body, bool hasBody) {
  HttpResult r;
  HINTERNET hs = OpenSession(false);
  if (!hs) { r.error = L"WinHttpOpen 失败"; return r; }

  HINTERNET hc = WinHttpConnect(hs, host.c_str(), INTERNET_PORT(443), 0);
  if (!hc) { WinHttpCloseHandle(hs); r.error = L"连接服务器失败"; return r; }

  HINTERNET hr = WinHttpOpenRequest(hc, verb, path.c_str(), NULL,
                                    WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
  if (!hr) {
    WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    r.error = L"创建请求失败";
    return r;
  }

  BOOL sent = WinHttpSendRequest(hr, headers.c_str(), (DWORD)headers.size(),
                                 hasBody ? (LPVOID)body.data() : WINHTTP_NO_REQUEST_DATA,
                                 hasBody ? (DWORD)body.size() : 0,
                                 hasBody ? (DWORD)body.size() : 0, 0);
  if (sent && WinHttpReceiveResponse(hr, NULL)) {
    DWORD code = 0;
    DWORD len = sizeof(code);
    WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &code, &len, WINHTTP_NO_HEADER_INDEX);
    r.status = code;
    r.ok = ReadAll(hr, r.body);
    if (!r.ok) r.error = L"读取响应失败";
  } else {
    DWORD e = GetLastError();
    wchar_t buf[96];
    swprintf(buf, 96, L"HTTPS 请求失败（WinHTTP 错误 %lu）", e);
    r.error = buf;
  }

  WinHttpCloseHandle(hr);
  WinHttpCloseHandle(hc);
  WinHttpCloseHandle(hs);
  return r;
}

static HttpResult HttpPost(const std::wstring& host, const std::wstring& path,
                           const std::wstring& headers, const std::string& body) {
  return HttpVerb(L"POST", host, path, headers, body, true);
}

static HttpResult HttpGet(const std::wstring& host, const std::wstring& path,
                          const std::wstring& headers) {
  return HttpVerb(L"GET", host, path, headers, std::string(), false);
}

static HttpResult HttpPostTrae(const std::string& token, const std::wstring& path,
                               const std::wstring& deviceId, const std::wstring& appVersion) {
  std::wstring headers = L"Content-Type: application/json\r\n";
  headers += L"Authorization: Cloud-IDE-JWT " + Utf8ToWide(token) + L"\r\n";
  if (!deviceId.empty()) headers += L"x-device-id: " + deviceId + L"\r\n";
  headers += L"x-device-type: windows\r\n";
  if (!appVersion.empty()) headers += L"x-app-version: " + appVersion + L"\r\n";
  return HttpPost(kApiHost, path, headers, kReqBody);
}

// ---------------------------------------------------------------- WebSocket（CDP）

static bool ParseWsUrl(const std::string& url, std::wstring& host, INTERNET_PORT& port, std::wstring& path) {
  std::string rest;
  if (url.compare(0, 5, "ws://") == 0) rest = url.substr(5);
  else return false;

  size_t slash = rest.find('/');
  std::string hostPort = (slash == std::string::npos) ? rest : rest.substr(0, slash);
  path = Utf8ToWide((slash == std::string::npos) ? "/" : rest.substr(slash));

  size_t colon = hostPort.rfind(':');
  if (colon == std::string::npos) return false;
  host = Utf8ToWide(hostPort.substr(0, colon));
  port = (INTERNET_PORT)atoi(hostPort.c_str() + colon + 1);
  return port != 0;
}

static std::string EvalMessage() {
  const char* expr =
    "(async () => {\n"
    "  const M = require(\"module\");\n"
    "  const flat = (k) => k.split(String.fromCharCode(92)).join(\"/\");\n"
    "  const keys = Object.keys(M._cache);\n"
    "  const ext = keys.find((k) => flat(k).includes(\"ai-completion/dist/extension.js\"))\n"
    "           || keys.find((k) => flat(k).includes(\"/extensions/\"));\n"
    "  if (!ext) return JSON.stringify({ error: \"no extension module loaded\" });\n"
    "  const vscode = M._load(\"vscode\", M._cache[ext], false);\n"
    "  if (!vscode || !vscode.commands) return JSON.stringify({ error: \"no vscode api\" });\n"
    "  const token = await vscode.commands.executeCommand(\"icube.cloudide.getByteCloudToken\");\n"
    "  if (!token) return JSON.stringify({ error: \"empty token\" });\n"
    "  return JSON.stringify({ token: token });\n"
    "})()";

  std::string msg = "{\"id\":1,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":\"";
  msg += JsonEscape(expr);
  msg += "\",\"returnByValue\":true,\"awaitPromise\":true,\"includeCommandLineAPI\":true}}";
  return msg;
}

static bool WsEvaluate(const std::wstring& host, INTERNET_PORT port, const std::wstring& path,
                       const std::string& message, std::string& reply, std::wstring& err) {
  HINTERNET hs = OpenSession(true);
  if (!hs) { err = L"WinHttpOpen 失败"; return false; }

  HINTERNET hc = WinHttpConnect(hs, host.c_str(), port, 0);
  if (!hc) { WinHttpCloseHandle(hs); err = L"连接扩展宿主失败"; return false; }

  HINTERNET hr = WinHttpOpenRequest(hc, L"GET", path.c_str(), NULL,
                                    WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0);
  if (!hr) {
    WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    err = L"创建 WebSocket 请求失败";
    return false;
  }

  WinHttpSetOption(hr, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
  BOOL ok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(hr, NULL);
  if (!ok) {
    WinHttpCloseHandle(hr);
    WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    err = L"WebSocket 握手失败";
    return false;
  }

  HINTERNET ws = WinHttpWebSocketCompleteUpgrade(hr, 0);
  WinHttpCloseHandle(hr);
  if (!ws) {
    WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    err = L"升级为 WebSocket 失败";
    return false;
  }

  bool got = false;
  DWORD e = WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                 (PVOID)message.data(), (DWORD)message.size());
  if (e == 0) {
    char tmp[8192];
    for (int i = 0; i < 200; ++i) {
      DWORD gotBytes = 0;
      WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE;
      DWORD rc = WinHttpWebSocketReceive(ws, tmp, sizeof(tmp), &gotBytes, &type);
      if (rc != 0) {
        wchar_t buf[96];
        swprintf(buf, 96, L"接收 CDP 响应失败（%lu）", rc);
        err = buf;
        break;
      }
      reply.append(tmp, gotBytes);
      if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE ||
          type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) { got = true; break; }
      if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) { err = L"扩展宿主关闭了连接"; break; }
    }
  } else {
    wchar_t buf[96];
    swprintf(buf, 96, L"发送 CDP 请求失败（%lu）", e);
    err = buf;
  }

  WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
  WinHttpCloseHandle(ws);
  WinHttpCloseHandle(hc);
  WinHttpCloseHandle(hs);
  return got;
}

static bool FindNodeWsUrl(const std::string& rawList, std::string& url) {
  std::string list = StripSpaces(rawList);
  size_t typePos = list.find("\"type\":\"node\"");
  if (typePos == std::string::npos) return false;
  size_t keyPos = list.find("\"webSocketDebuggerUrl\":", typePos);
  if (keyPos == std::string::npos) keyPos = list.find("\"webSocketDebuggerUrl\":");
  if (keyPos == std::string::npos) return false;
  size_t colon = list.find(':', keyPos);
  if (colon == std::string::npos) return false;
  size_t p = SkipWs(list, colon + 1);
  return ReadJsonStringAt(list, p, url) && !url.empty();
}

// ---------------------------------------------------------------- 设备信息与凭证

static std::wstring Env(const wchar_t* name) {
  wchar_t buf[1024];
  DWORD n = GetEnvironmentVariableW(name, buf, 1024);
  return n ? std::wstring(buf, n) : L"";
}

static std::wstring DetectDeviceId() {
  std::string data = ReadFileBytes(Env(L"APPDATA") + L"\\Trae CN\\User\\globalStorage\\storage.json");
  if (data.empty()) return L"";
  const std::string key = "\"iCubeAuthInfo://icube-dc:";
  size_t p = data.find(key);
  if (p == std::string::npos) return L"";
  p += key.size();
  std::string digits;
  while (p < data.size() && isdigit((unsigned char)data[p])) digits += data[p++];
  return Utf8ToWide(digits);
}

static std::wstring DetectAppVersion() {
  std::string data = ReadFileBytes(Env(L"LOCALAPPDATA") + L"\\Programs\\Trae CN\\resources\\app\\package.json");
  std::string version;
  if (!JsonString(data, "version", version)) return L"";
  return Utf8ToWide(version);
}

static std::wstring TokenCachePath() {
  return ExeDir() + L"\\token.txt";
}

static std::string ReadCachedToken() {
  std::string t = ReadFileBytes(TokenCachePath());
  size_t a = t.find_first_not_of(" \r\n\t");
  size_t b = t.find_last_not_of(" \r\n\t");
  if (a == std::string::npos) return "";
  return t.substr(a, b - a + 1);
}

static void SaveCachedToken(const std::string& token) {
  WriteFileBytes(TokenCachePath(), token);
}

static bool FetchTokenFromTrae(std::string& token, std::wstring& source, std::wstring& err) {
  std::vector<DWORD> pids = TraePids();
  if (pids.empty()) { err = L"Trae 没有运行"; return false; }

  std::vector<USHORT> ports = ListeningPortsOf(pids);
  for (USHORT port : ports) {
    std::string list;
    if (!HttpGetText(L"127.0.0.1", port, L"/json/list", list)) continue;

    std::string wsUrl;
    if (!FindNodeWsUrl(list, wsUrl)) continue;

    std::wstring host, path;
    INTERNET_PORT wsPort = 0;
    if (!ParseWsUrl(wsUrl, host, wsPort, path)) continue;

    std::string reply;
    std::wstring e;
    if (!WsEvaluate(host, wsPort, path, EvalMessage(), reply, e)) {
      err = e;
      continue;
    }

    std::string value;
    if (!JsonString(reply, "value", value)) {
      err = L"CDP 响应里没有结果";
      continue;
    }
    std::string tok;
    if (JsonString(value, "token", tok) && !tok.empty()) {
      token = tok;
      source = L"Trae 进程（官方命令）";
      return true;
    }
    std::string jsErr;
    if (JsonString(value, "error", jsErr)) err = L"扩展宿主报错：" + Utf8ToWide(jsErr);
  }

  if (err.empty()) err = L"没有找到 Trae 的扩展宿主端口";
  return false;
}

// ---------------------------------------------------------------- WorkBuddy 凭证
// WorkBuddy 的 accessToken 以 $wbEncrypted 信封加密存在本地，
// 用 WorkBuddy.exe 自身的 Electron 原生绑定拿到 atRestSecretKey，再解密。

static const wchar_t* kWbHost = L"www.workbuddy.cn";
static const wchar_t* kWbStatusPath = L"/v2/billing/meter/checkin-activity-status";
static const wchar_t* kWbClaimPath = L"/v2/billing/meter/daily-checkin";
// 成长中心「派 Buddy 去旅行」：info 拿伙伴资料，status 看旅行进度，claim 领奖励
static const wchar_t* kWbBuddyInfoPath = L"/v2/activity/growth/buddy/info";
static const wchar_t* kWbTravelStatusPath = L"/v2/activity/growth/buddy/travel/status";
static const wchar_t* kWbTravelConfigPath = L"/v2/activity/growth/buddy/travel/config";
static const wchar_t* kWbTravelDepartPath = L"/v2/activity/growth/buddy/travel/depart";
static const wchar_t* kWbTravelPath = L"/v2/activity/growth/buddy/travel/claim";

struct WbAuth {
  std::string token;
  std::wstring uid;
};

static const char* kWbTokenScript = R"JS(
const fs = require('fs');
const path = require('path');
const crypto = require('crypto');

function keyId(buf) { return crypto.createHash('sha256').update(buf).digest('hex').slice(0, 16); }
function lp(s) { const b = Buffer.from(s, 'utf8'); const n = Buffer.allocUnsafe(4); n.writeUInt32BE(b.length); return Buffer.concat([n, b]); }
function aad(suite, kid, framing) {
  const tag = framing === 'file' ? 'WBEF1' : 'WBEV1';
  const e = framing === 'file' ? 1 : 2;
  return Buffer.concat([
    Buffer.from('WB-AAD\0', 'ascii'), Buffer.from([1]), lp(tag), lp('sym-v1'),
    Buffer.from([0, 0, 0, suite]), lp(kid), Buffer.from([e]), Buffer.from([0]), Buffer.from([0])
  ]);
}
function open(key, envStr) {
  const env = JSON.parse(Buffer.from(envStr, 'base64').toString('utf8'));
  for (const framing of ['field', 'file']) {
    try {
      const d = crypto.createDecipheriv('aes-256-gcm', key, Buffer.from(env.nonce, 'base64'), { authTagLength: 16 });
      d.setAAD(aad(env.suite, env.keyId, framing));
      d.setAuthTag(Buffer.from(env.authTag, 'base64'));
      return { env: env, plain: Buffer.concat([d.update(Buffer.from(env.ciphertext, 'base64')), d.final()]) };
    } catch (e) {}
  }
  throw new Error('decrypt failed');
}
try {
  const info = path.join(process.env.LOCALAPPDATA, 'CodeBuddyExtension', 'Data', 'Public', 'auth', 'workbuddy-desktop.info');
  const kbFile = path.join(process.env.USERPROFILE, '.workbuddy', 'keyblob');
  const payload = JSON.parse(String(process._linkedBinding('electron_browser_workbuddy_storage').loggerGet()));
  const protector = crypto.createHash('sha256').update(payload.atRestSecretKey, 'utf8').digest();
  let master = null;
  try {
    const kb = JSON.parse(fs.readFileSync(kbFile, 'utf8'));
    const slot = (kb.slots || []).filter(function (s) { return s.type === 'static-v1'; })[0];
    if (slot) master = open(protector, slot.wrapped).plain;
  } catch (e) {}
  const data = JSON.parse(fs.readFileSync(info, 'utf8'));
  const out = { uid: String((data.account && data.account.uid) || ''), accessToken: '', refreshToken: '' };
  ['accessToken', 'refreshToken'].forEach(function (k) {
    const v = (data.auth || {})[k];
    if (!v || v.$wbEncrypted !== 1) return;
    const env = JSON.parse(Buffer.from(v.envelope, 'base64').toString('utf8'));
    const key = env.keyId === keyId(protector) ? protector : (master && env.keyId === keyId(master) ? master : null);
    if (key) out[k] = open(key, v.envelope).plain.toString('utf8');
  });
  process.stdout.write(JSON.stringify(out));
} catch (e) {
  process.stdout.write(JSON.stringify({ error: String((e && e.message) || e) }));
}
)JS";

static std::wstring WbExePath() {
  std::wstring pf = Env(L"ProgramFiles");
  std::wstring la = Env(L"LOCALAPPDATA");
  std::wstring cands[2] = {
    pf + L"\\WorkBuddy\\WorkBuddy.exe",
    la + L"\\Programs\\WorkBuddy\\WorkBuddy.exe",
  };
  for (const std::wstring& p : cands) {
    if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) return p;
  }
  return L"";
}

// 运行子进程并捕获 stdout（带一个附加环境变量）
static bool RunCapture(const std::wstring& exe, const std::wstring& args,
                       const std::wstring& envKey, const std::wstring& envVal,
                       std::string& out, std::wstring& err, DWORD timeoutMs) {
  SECURITY_ATTRIBUTES sa = {};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE rd = NULL, wr = NULL;
  if (!CreatePipe(&rd, &wr, &sa, 0)) { err = L"创建管道失败"; return false; }
  SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = wr;
  si.hStdError = wr;

  std::vector<wchar_t> env;
  LPWSTR cur = GetEnvironmentStringsW();
  if (cur) {
    for (LPWSTR p = cur; *p; p += wcslen(p) + 1) {
      std::wstring entry(p);
      std::wstring key = entry.substr(0, entry.find(L'='));
      if (_wcsicmp(key.c_str(), envKey.c_str()) == 0) continue;
      for (wchar_t ch : entry) env.push_back(ch);
      env.push_back(L'\0');
    }
    FreeEnvironmentStringsW(cur);
  }
  for (wchar_t ch : (envKey + L"=" + envVal)) env.push_back(ch);
  env.push_back(L'\0');
  env.push_back(L'\0');

  std::wstring cmd = L"\"" + exe + L"\" " + args;
  PROCESS_INFORMATION pi = {};
  BOOL created = CreateProcessW(NULL, const_cast<LPWSTR>(cmd.c_str()), NULL, NULL, TRUE,
                                CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
                                env.data(), NULL, &si, &pi);
  CloseHandle(wr);
  if (!created) {
    CloseHandle(rd);
    err = L"启动 WorkBuddy.exe 失败";
    return false;
  }

  bool okRun = true;
  if (WaitForSingleObject(pi.hProcess, timeoutMs) == WAIT_TIMEOUT) {
    TerminateProcess(pi.hProcess, 0);
    err = L"读取 WorkBuddy 凭证超时";
    okRun = false;
  }

  DWORD avail = 0;
  while (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0) {
    std::string chunk(avail, '\0');
    DWORD got = 0;
    if (!ReadFile(rd, &chunk[0], avail, &got, NULL) || got == 0) break;
    chunk.resize(got);
    out += chunk;
  }

  CloseHandle(rd);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return okRun;
}

static bool WbFetchAuth(WbAuth& auth, std::wstring& err) {
  std::wstring exe = WbExePath();
  if (exe.empty()) { err = L"没有找到 WorkBuddy.exe"; return false; }

  std::wstring dir = Env(L"TEMP") + L"\\AutoSignIn";
  CreateDirectoryW(dir.c_str(), NULL);
  std::wstring script = dir + L"\\wb_token.js";
  if (!WriteFileBytes(script, std::string(kWbTokenScript))) {
    err = L"无法写入临时脚本";
    return false;
  }

  std::string out;
  std::wstring runErr;
  bool got = false;
  // WorkBuddy 客户端会频繁改写登录态文件，偶尔会撞上文件锁（EPERM），重试一次即可
  for (int attempt = 0; attempt < 2 && !got; ++attempt) {
    out.clear();
    runErr.clear();
    if (!RunCapture(exe, L"\"" + script + L"\"", L"ELECTRON_RUN_AS_NODE", L"1", out, runErr, 25000)) {
      err = runErr.empty() ? L"调用 WorkBuddy 失败" : runErr;
      return false;
    }

    std::string jsErr;
    if (!JsonString(out, "error", jsErr)) { got = true; break; }

    err = L"凭证解密失败：" + Utf8ToWide(jsErr);
    if (attempt == 0) Sleep(1200);
  }
  if (!got) return false;
  err.clear();

  std::string token, uid;
  if (!JsonString(out, "accessToken", token) || token.empty()) {
    err = L"没有解出 WorkBuddy accessToken";
    return false;
  }
  auth.token = token;
  auth.uid = JsonString(out, "uid", uid) ? Utf8ToWide(uid) : L"";
  return true;
}

// ---------------------------------------------------------------- 签到流程

struct AttemptResult {
  bool ok = false;
  long credits = 0;
  bool traveling = false;     // 仅 Buddy 用：伙伴是否在路上
  bool limitReached = false;  // 仅 Buddy 用：今日是否已派过
  bool rateLimited = false;   // 被服务端限流（Too Many Requests / 429）
  std::wstring summary;
  std::wstring detail;
};

static long CreditsOf(const std::string& body) {
  long v = 0;
  if (JsonLong(body, "credits", v) && v > 0) return v;
  if (JsonLong(body, "extra_credits", v) && v > 0) return v;
  return 0;
}

static bool IsAuthFailure(const HttpResult& r) {
  long code = -1;
  if (r.status == 401) return true;
  return JsonLong(r.body, "code", code) && code == 1001;
}

// 服务端限流：HTTP 429 / code 3004 / 文案 Too Many Requests
static bool IsRateLimited(const HttpResult& r) {
  if (r.status == 429) return true;
  long code = -1;
  if (JsonLong(r.body, "code", code) && code == 3004) return true;
  return r.body.find("Too Many Requests") != std::string::npos ||
         r.body.find("too many requests") != std::string::npos;
}

static AttemptResult RunAttempt(const std::wstring& deviceId, const std::wstring& appVersion) {
  AttemptResult res;

  std::string token;
  std::wstring src, err;
  if (FetchTokenFromTrae(token, src, err)) {
    SaveCachedToken(token);
    res.detail = L"凭证：" + src;
  } else {
    token = ReadCachedToken();
    if (token.empty()) {
      res.summary = L"没找到凭证：请先打开 Trae 并登录";
      res.detail = err;
      LogLine(L"失败：" + res.summary + L"（" + err + L"）");
      return res;
    }
    res.detail = L"凭证：本地缓存（" + err + L"）";
  }

  HttpResult st = HttpPostTrae(token, kStatusPath, deviceId, appVersion);

  if (st.ok && (st.status == 401 || IsAuthFailure(st))) {
    std::string fresh;
    std::wstring src2, err2;
    if (FetchTokenFromTrae(fresh, src2, err2)) {
      token = fresh;
      SaveCachedToken(token);
      res.detail = L"凭证：重新获取（" + src2 + L"）";
      st = HttpPostTrae(token, kStatusPath, deviceId, appVersion);
    }
  }

  if (!st.ok) {
    res.summary = L"网络请求失败";
    res.detail = st.error;
    LogLine(L"失败：" + res.summary + L"（" + st.error + L"）");
    return res;
  }
  if (st.status != 200) {
    long code = -1;
    JsonLong(st.body, "code", code);
    wchar_t buf[128];
    swprintf(buf, 128, L"查询状态失败：HTTP %lu，code=%ld", st.status, code);
    res.summary = buf;
    res.rateLimited = IsRateLimited(st);
    res.detail = Utf8ToWide(st.body.substr(0, 200));
    LogLine(L"失败：" + res.summary);
    return res;
  }

  bool enable = true, checked = false;
  JsonBool(st.body, "enable", enable);
  JsonBool(st.body, "checked_in", checked);

  if (!enable) {
    res.summary = L"当前账号或设备未开放签到";
    res.detail = Utf8ToWide(st.body.substr(0, 200));
    LogLine(L"失败：" + res.summary);
    return res;
  }

  if (checked) {
    long credits = CreditsOf(st.body);
    res.ok = true;
    res.credits = credits;
    res.summary = credits > 0
      ? L"今天已经签到过了（已得 " + std::to_wstring(credits) + L" 积分）"
      : L"今天已经签到过了";
    LogLine(res.summary);
    return res;
  }

  HttpResult claim = HttpPostTrae(token, kClaimPath, deviceId, appVersion);
  long code = -1;
  bool claimOk = claim.ok && claim.status == 200 && JsonLong(claim.body, "code", code) && code == 0;

  LogLine(L"claim 原始响应：" + Utf8ToWide(claim.body.substr(0, 500)));

  if (claimOk) {
    // claim 的响应体只有 {code:0,message:"success"}，积分数需要回查 status
    HttpResult after = HttpPostTrae(token, kStatusPath, deviceId, appVersion);
    long credits = CreditsOf(after.body);
    res.ok = true;
    res.credits = credits;
    res.summary = credits > 0
      ? L"签到成功，本次获得 " + std::to_wstring(credits) + L" 积分"
      : L"签到成功（请到 Trae 个人主页查看积分）";
    LogLine(res.summary);
    return res;
  }

  // 业务失败时再查一次状态，避免把「重复领取」误报成失败
  HttpResult verify = HttpPostTrae(token, kStatusPath, deviceId, appVersion);
  bool nowChecked = false;
  JsonBool(verify.body, "checked_in", nowChecked);
  if (verify.ok && verify.status == 200 && nowChecked) {
    res.ok = true;
    res.credits = CreditsOf(verify.body);
    res.summary = L"今天已经签到过了（重复领取被忽略）";
    LogLine(res.summary);
    return res;
  }

  std::string msg;
  JsonString(claim.body, "message", msg);
  res.summary = L"签到失败" + (msg.empty() ? L"" : L"：" + Utf8ToWide(msg));
  res.rateLimited = IsRateLimited(claim);
  res.detail = Utf8ToWide(claim.body.substr(0, 200));
  LogLine(res.summary + L"（" + res.detail + L"）");
  return res;
}

static HttpResult WbPostBody(const WbAuth& auth, const std::wstring& path, const std::string& body) {
  std::wstring headers = L"Content-Type: application/json\r\nAccept: application/json\r\n";
  headers += L"Authorization: Bearer " + Utf8ToWide(auth.token) + L"\r\n";
  if (!auth.uid.empty()) headers += L"X-User-Id: " + auth.uid + L"\r\n";
  return HttpPost(kWbHost, path, headers, body);
}

static HttpResult WbPost(const WbAuth& auth, const std::wstring& path) {
  return WbPostBody(auth, path, "{}");
}

static AttemptResult RunWorkBuddyAttempt() {
  AttemptResult res;

  WbAuth auth;
  std::wstring err;
  if (!WbFetchAuth(auth, err)) {
    res.summary = L"取不到 WorkBuddy 凭证";
    res.detail = err;
    LogLine(L"[WorkBuddy] 失败：" + res.summary + L"（" + err + L"）");
    return res;
  }

  HttpResult st = WbPost(auth, kWbStatusPath);
  if (st.ok && (st.status == 401 || st.status == 403)) {
    WbAuth fresh;
    std::wstring err2;
    if (WbFetchAuth(fresh, err2)) {
      auth = fresh;
      st = WbPost(auth, kWbStatusPath);
    }
  }

  if (!st.ok) {
    res.summary = L"网络请求失败";
    res.detail = st.error;
    LogLine(L"[WorkBuddy] 失败：" + res.summary + L"（" + st.error + L"）");
    return res;
  }

  long code = -1;
  JsonLong(st.body, "code", code);
  if (st.status != 200 || code != 0) {
    wchar_t buf[128];
    swprintf(buf, 128, L"查询状态失败：HTTP %lu，code=%ld", st.status, code);
    res.summary = buf;
    res.rateLimited = IsRateLimited(st);
    res.detail = Utf8ToWide(st.body.substr(0, 200));
    LogLine(L"[WorkBuddy] 失败：" + res.summary + L"（" + res.detail + L"）");
    return res;
  }

  bool active = true, checked = false;
  JsonBool(st.body, "active", active);
  JsonBool(st.body, "today_checked_in", checked);
  long credit = 0;
  JsonLong(st.body, "today_credit", credit);

  if (!active) {
    res.summary = L"当前没有可参与的签到活动";
    res.detail = Utf8ToWide(st.body.substr(0, 200));
    LogLine(L"[WorkBuddy] 失败：" + res.summary);
    return res;
  }

  if (checked) {
    res.ok = true;
    res.credits = credit;
    res.summary = credit > 0
      ? L"今天已经签到过了（今日 +" + std::to_wstring(credit) + L" 积分）"
      : L"今天已经签到过了";
    LogLine(L"[WorkBuddy] " + res.summary);
    return res;
  }

  HttpResult claim = WbPost(auth, kWbClaimPath);
  LogLine(L"[WorkBuddy] claim 原始响应：" + Utf8ToWide(claim.body.substr(0, 500)));

  code = -1;
  bool claimOk = claim.ok && claim.status == 200 && JsonLong(claim.body, "code", code) && code == 0;

  if (claimOk) {
    HttpResult after = WbPost(auth, kWbStatusPath);
    long todayCredit = 0;
    JsonLong(after.body, "today_credit", todayCredit);
    res.ok = true;
    res.credits = todayCredit;
    res.summary = todayCredit > 0
      ? L"签到成功，本次获得 " + std::to_wstring(todayCredit) + L" 积分"
      : L"签到成功（请到 WorkBuddy 查看积分）";
    LogLine(L"[WorkBuddy] " + res.summary);
    return res;
  }

  // 业务失败时再查一次状态，避免把「重复领取」误报成失败
  HttpResult verify = WbPost(auth, kWbStatusPath);
  bool nowChecked = false;
  JsonBool(verify.body, "today_checked_in", nowChecked);
  if (verify.ok && verify.status == 200 && nowChecked) {
    long todayCredit = 0;
    JsonLong(verify.body, "today_credit", todayCredit);
    res.ok = true;
    res.credits = todayCredit;
    res.summary = L"今天已经签到过了（重复领取被忽略）";
    LogLine(L"[WorkBuddy] " + res.summary);
    return res;
  }

  std::string msg;
  JsonString(claim.body, "msg", msg);
  if (msg.empty()) JsonString(claim.body, "message", msg);
  res.summary = L"签到失败" + (msg.empty() ? L"" : L"：" + Utf8ToWide(msg));
  res.rateLimited = IsRateLimited(claim);
  res.detail = Utf8ToWide(claim.body.substr(0, 200));
  LogLine(L"[WorkBuddy] " + res.summary + L"（" + res.detail + L"）");
  return res;
}

// ---------------------------------------------------------------- Buddy 旅行

static HttpResult WbGet(const WbAuth& auth, const std::wstring& path) {
  std::wstring headers = L"Accept: application/json\r\n";
  headers += L"Authorization: Bearer " + Utf8ToWide(auth.token) + L"\r\n";
  if (!auth.uid.empty()) headers += L"X-User-Id: " + auth.uid + L"\r\n";
  return HttpGet(kWbHost, path, headers);
}

// 下一次要查旅行状态的时间（GetTickCount64 基准），0 表示不用轮询
static ULONGLONG g_travelNextPollAt = 0;
static volatile LONG g_buddyBusy = 0;

static std::wstring FmtCountdown(long seconds) {
  if (seconds <= 0) return L"马上";
  long h = seconds / 3600, m = (seconds % 3600) / 60;
  if (h > 0) return std::to_wstring(h) + L"小时" + std::to_wstring(m) + L"分";
  if (m > 0) return std::to_wstring(m) + L"分钟";
  return L"不到1分钟";
}

static std::wstring FmtClockFromNow(long seconds) {
  time_t t = time(NULL) + (time_t)(seconds > 0 ? seconds : 0);
  struct tm* lt = localtime(&t);
  if (!lt) return L"";
  wchar_t buf[16];
  swprintf(buf, 16, L"%02d:%02d", lt->tm_hour, lt->tm_min);
  return buf;
}

// 成长中心旅行模块：
//   GET  /activity/growth/buddy/travel/status  -> state + arrive_at + server_now + reward_credit
//   POST /activity/growth/buddy/travel/claim   -> 伙伴回来后领奖励
// 在路上（state=traveling）时按到达时间倒计时，并安排 10 分钟后再查一次。
static AttemptResult RunBuddyTravelAttempt() {
  AttemptResult res;

  WbAuth auth;
  std::wstring err;
  if (!WbFetchAuth(auth, err)) {
    res.summary = L"取不到 WorkBuddy 凭证";
    res.detail = err;
    LogLine(L"[Buddy] 失败：" + res.summary + L"（" + err + L"）");
    return res;
  }

  std::wstring buddyName;
  HttpResult info = WbGet(auth, kWbBuddyInfoPath);
  if (info.ok && info.status == 200) {
    long icode = -1;
    if (JsonLong(info.body, "code", icode) && icode == 0) {
      std::string name;
      if (JsonString(info.body, "name", name)) buddyName = Utf8ToWide(name);
    }
  }
  res.detail = buddyName;

  long code = -1;
  long arriveAt = 0, serverNow = 0, reward = 0;
  std::string state, loc;
  bool dailyLimit = false;
  std::wstring departFail;      // 派出去失败的原因（如果有）

  // 第一轮先看状态；不在路上且今日还有额度，就自动派出去，然后再查一次拿倒计时
  for (int pass = 0; pass < 2; ++pass) {
    HttpResult st = WbGet(auth, kWbTravelStatusPath);
    LogLine(L"[Buddy] travel/status：" + Utf8ToWide(st.body.substr(0, 500)));

    code = -1;
    if (!st.ok || st.status != 200 || !JsonLong(st.body, "code", code) || code != 0) {
      g_travelNextPollAt = GetTickCount64() + 600000;   // 查失败也别放弃，10 分钟后再试
      res.summary = L"查旅行状态失败";
      LogLine(L"[Buddy] 失败：" + res.summary + L"（" + Utf8ToWide(st.body.substr(0, 160)) + L"）");
      return res;
    }

    JsonString(st.body, "state", state);
    JsonString(st.body, "name", loc);              // location.name，如「咖啡馆」
    JsonLong(st.body, "arrive_at", arriveAt);
    JsonLong(st.body, "server_now", serverNow);
    JsonLong(st.body, "reward_credit", reward);
    JsonBool(st.body, "daily_limit_reached", dailyLimit);

    if (state == "traveling" || pass > 0 || dailyLimit) break;

    // 不在路上：从配置里挑一个地点，POST travel/depart 派出去
    long locId = 0;
    std::wstring locName;
    HttpResult cfg = WbGet(auth, kWbTravelConfigPath);
    long ccode = -1;
    if (cfg.ok && cfg.status == 200 && JsonLong(cfg.body, "code", ccode) && ccode == 0) {
      JsonLong(cfg.body, "id", locId);
      std::string n;
      if (JsonString(cfg.body, "name", n)) locName = Utf8ToWide(n);
    }
    if (locId <= 0) { locId = 1; locName = L"咖啡馆"; }   // 配置取不到时用默认地点

    char body[64];
    snprintf(body, sizeof(body), "{\"location_id\":%ld}", locId);
    HttpResult dep = WbPostBody(auth, kWbTravelDepartPath, body);
    LogLine(L"[Buddy] travel/depart(" + locName + L") 原始响应：" + Utf8ToWide(dep.body.substr(0, 300)));

    long dcode = -1;
    if (dep.ok && dep.status == 200 && JsonLong(dep.body, "code", dcode) && dcode == 0) {
      LogLine(L"[Buddy] 已派 " + (buddyName.empty() ? std::wstring(L"伙伴") : buddyName) + L" 去「" + locName + L"」旅行");
      continue;             // 立刻再查一次状态，拿倒计时
    }

    std::string dmsg;
    JsonString(dep.body, "msg", dmsg);
    departFail = Utf8ToWide(dmsg);
    if (departFail.empty()) departFail = L"HTTP " + std::to_wstring(dep.status);
    LogLine(L"[Buddy] 派出失败：" + departFail);
    break;
  }

  std::wstring wloc = Utf8ToWide(loc);
  long remaining = arriveAt - serverNow;

  if (state == "traveling") {
    if (remaining < 0) remaining = 0;
    long pollSec = 600;                                    // 每 10 分钟查一次
    if (remaining > 0 && remaining < 600) pollSec = remaining + 30;  // 快回来了就等到点再查
    g_travelNextPollAt = GetTickCount64() + (ULONGLONG)pollSec * 1000;
    res.ok = true;
    res.traveling = true;
    res.limitReached = dailyLimit;
    res.summary = (wloc.empty() ? L"旅行中" : L"旅行中：" + wloc) +
                  L" " + FmtCountdown(remaining) +
                  L"（" + FmtClockFromNow(remaining) + L" 归来）";
    LogLine(L"[Buddy] " + res.summary);
    return res;
  }

  // 不在路上：停止轮询，顺手把回来的奖励领掉
  g_travelNextPollAt = 0;
  res.limitReached = dailyLimit;

  HttpResult claim = WbPost(auth, kWbTravelPath);
  LogLine(L"[Buddy] claim 原始响应：" + Utf8ToWide(claim.body.substr(0, 500)));

  code = -1;
  bool claimOk = claim.ok && claim.status == 200 && JsonLong(claim.body, "code", code) && code == 0;

  if (claimOk) {
    long credits = 0;
    if (!JsonLong(claim.body, "credits", credits)) JsonLong(claim.body, "credit", credits);
    if (credits <= 0) credits = reward;
    res.ok = true;
    res.credits = credits;
    res.summary = credits > 0
      ? L"旅行奖励已领取，+" + std::to_wstring(credits) + L" 积分"
      : L"旅行奖励已领取";
    LogLine(L"[Buddy] " + res.summary);
    return res;
  }

  std::string msg;
  JsonString(claim.body, "msg", msg);
  if (msg.empty()) JsonString(claim.body, "message", msg);
  std::wstring wmsg = Utf8ToWide(msg);

  // 403 = 没有可领奖励："not arrived yet" 说明还在路上，其余当作在营地待命
  if (claim.status == 403 && wmsg.find(L"not arrived") != std::wstring::npos) {
    g_travelNextPollAt = GetTickCount64() + 600000;
    res.ok = true;
    res.summary = L"伙伴还在路上，10 分钟后再看";
    LogLine(L"[Buddy] " + res.summary);
    return res;
  }

  if (claim.status == 403) {
    res.ok = true;
    res.summary = L"在营地待命" +
                  (departFail.empty() ? L"" : L"（派出失败：" + departFail + L"）") +
                  (reward > 0 ? L"（下次旅行可得 " + std::to_wstring(reward) + L" 积分）" : L"");
    LogLine(L"[Buddy] " + res.summary);
    return res;
  }

  res.summary = L"领旅行奖励失败" + (wmsg.empty() ? L"" : L"：" + wmsg);
  res.detail = buddyName.empty() ? Utf8ToWide(claim.body.substr(0, 200)) : buddyName;
  LogLine(L"[Buddy] " + res.summary + L"（" + Utf8ToWide(claim.body.substr(0, 200)) + L"）");
  return res;
}

// ---------------------------------------------------------------- 积分监控
//
// 每 15 分钟采样一次：
//   Trae      -> POST /trae/api/v2/pay/ide_user_ent_usage（余额 / 套餐额度 / 最早到期）
//   WorkBuddy -> POST /v2/billing/meter/checkin-activity-status（累计签到积分 / 活动截止）
//               + /billing/meter/get-user-resource-summary（真实剩余，网页版同款）
//               + /billing/meter/get-user-resource-free-packages（逐包到期明细）
// 结果写入 exe 同目录 credit_history.csv，界面顶部实时显示「哪个软件的积分先过期」，
// 采样失败（登录态失效）时置顶弹窗提醒重新登录。

static const wchar_t* kTraeUsagePath = L"/trae/api/v2/pay/ide_user_ent_usage";
// WorkBuddy 网页版「积分明细」弹窗同款接口（www.workbuddy.cn，Bearer + X-User-Id）：
//   /billing/meter/get-user-resource-summary        -> TotalCredits（真实剩余）+ CreditGroups 分组
//   /billing/meter/get-user-resource-free-packages  -> 逐包明细（剩余/总量/到期时间/来源）
static const wchar_t* kWbSummaryPath  = L"/billing/meter/get-user-resource-summary";
static const wchar_t* kWbFreePkgsPath = L"/billing/meter/get-user-resource-free-packages";
// benefit（平台奖励积分）范围对应的包代码，与网页版 getScopePackageCodes("benefit") 一致
static const char* kWbBenefitCodes =
  "[\"TCACA_code_006_DbXS0lrypC\",\"TCACA_code_007_nzdH5h4Nl0\",\"TCACA_code_008_cfWoLwvjU4\"]";

// 线程封装在后面才定义，这里前置声明
static bool StartThread(LPTHREAD_START_ROUTINE proc, volatile LONG* flag);

static std::wstring CreditCsvPath() { return ExeDir() + L"\\credit_history.csv"; }

static long long SysTimeToUnixMs(const SYSTEMTIME& st) {
  FILETIME ft;
  if (!SystemTimeToFileTime(&st, &ft)) return 0;
  ULARGE_INTEGER u;
  u.LowPart = ft.dwLowDateTime;
  u.HighPart = ft.dwHighDateTime;
  return (long long)(u.QuadPart / 10000ULL) - 11644473600000LL;
}

static bool UnixMsToLocalSystem(long long ms, SYSTEMTIME& st) {
  if (ms <= 0) return false;
  ULARGE_INTEGER u;
  u.QuadPart = (unsigned long long)(ms + 11644473600000LL) * 10000ULL;
  FILETIME ft; ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart;
  FILETIME local;
  if (!FileTimeToLocalFileTime(&ft, &local)) return false;
  if (!FileTimeToSystemTime(&local, &st)) return false;
  return true;
}

static std::wstring MsToDate(long long unixMs) {
  SYSTEMTIME st;
  if (!UnixMsToLocalSystem(unixMs, st)) return L"";
  wchar_t buf[32];
  swprintf(buf, 32, L"%04d-%02d-%02d", st.wYear, st.wMonth, st.wDay);
  return buf;
}

// "2026-12-31 23:59:59"（本地时间）-> unix ms；解析失败返回 0
static long long WbEndTimeToMs(const std::string& s) {
  if (s.size() < 19) return 0;
  SYSTEMTIME st = {};
  auto num = [&](size_t off) -> int { return atoi(s.c_str() + off); };
  st.wYear = num(0); st.wMonth = num(5); st.wDay = num(8);
  st.wHour = num(11); st.wMinute = num(14); st.wSecond = num(17);
  if (st.wYear < 2000 || st.wMonth < 1 || st.wMonth > 12) return 0;
  return SysTimeToUnixMs(st);
}

static std::wstring FmtAmount(double v) {
  wchar_t buf[40];
  swprintf(buf, 40, L"%.1f", v);
  return buf;
}

static void AppendCsv(const CreditSample& s) {
  bool needHeader = false;
  {
    FILE* probe = _wfopen(CreditCsvPath().c_str(), L"rb");
    if (!probe) needHeader = true;
    else fclose(probe);
  }
  FILE* f = _wfopen(CreditCsvPath().c_str(), L"ab");
  if (!f) return;
  if (needHeader) {
    std::string head = "time,trae_balance,trae_quota,trae_expiring,trae_expire_ms,workbuddy_end_ms,workbuddy_remain,workbuddy_benefit_remain\r\n";
    fwrite(head.data(), 1, head.size(), f);
  }
  char line[256];
  snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d,%.2f,%.2f,%.2f,%lld,%lld,%.2f,%.2f\r\n",
           s.t.wYear, s.t.wMonth, s.t.wDay, s.t.wHour, s.t.wMinute,
           s.traeBalance, s.traeQuota, s.traeExpiring, s.traeExpireMs, s.wbEndMs,
           s.wbRemain, s.wbBenefitRemain);
  fwrite(line, 1, strlen(line), f);
  fclose(f);
}

// 整表重写（旧格式表头带 wb_* / 累计积分列时一次性迁移过来）
static void WriteAllCsv(const std::vector<CreditSample>& v) {
  FILE* f = _wfopen(CreditCsvPath().c_str(), L"wb");
  if (!f) return;
  const char* head = "time,trae_balance,trae_quota,trae_expiring,trae_expire_ms,workbuddy_end_ms,workbuddy_remain,workbuddy_benefit_remain\r\n";
  fwrite(head, 1, strlen(head), f);
  for (const auto& s : v) {
    char line[256];
    snprintf(line, sizeof(line), "%04d-%02d-%02d %02d:%02d,%.2f,%.2f,%.2f,%lld,%lld,%.2f,%.2f\r\n",
             s.t.wYear, s.t.wMonth, s.t.wDay, s.t.wHour, s.t.wMinute,
             s.traeBalance, s.traeQuota, s.traeExpiring, s.traeExpireMs, s.wbEndMs,
             s.wbRemain, s.wbBenefitRemain);
    fwrite(line, 1, strlen(line), f);
  }
  fclose(f);
}

static void LoadCsv() {
  std::string data = ReadFileBytes(CreditCsvPath());
  if (data.empty()) return;
  const char* kNewHead = "time,trae_balance,trae_quota,trae_expiring,trae_expire_ms,workbuddy_end_ms,workbuddy_remain,workbuddy_benefit_remain";
  bool needMigrate = data.compare(0, strlen(kNewHead), kNewHead) != 0;
  size_t pos = 0;
  std::vector<CreditSample> loaded;
  while (pos < data.size()) {
    size_t e = data.find('\n', pos);
    if (e == std::string::npos) e = data.size();
    std::string line = data.substr(pos, e - pos);
    pos = e + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || line[0] == 't' /* header: time,... */) continue;
    // 按逗号个数判断这是哪一版的行：8 个逗号=旧 9 列（含累计积分），7 个=新 8 列，≤6 个=更早的 7 列
    int commas = 0;
    for (char c : line) if (c == ',') ++commas;
    CreditSample s;
    if (commas >= 8) {
      int n = sscanf(line.c_str(), "%d-%d-%d %d:%d,%lf,%lf,%lf,%lld,%ld,%lld,%lf,%lf",
                     &s.t.wYear, &s.t.wMonth, &s.t.wDay, &s.t.wHour, &s.t.wMinute,
                     &s.traeBalance, &s.traeQuota, &s.traeExpiring,
                     &s.traeExpireMs, &s.wbCredits, &s.wbEndMs,
                     &s.wbRemain, &s.wbBenefitRemain);
      if (n >= 11) { if (s.traeQuota > 0) loaded.push_back(s); }
    } else if (commas == 7) {
      int n = sscanf(line.c_str(), "%d-%d-%d %d:%d,%lf,%lf,%lf,%lld,%lld,%lf,%lf",
                     &s.t.wYear, &s.t.wMonth, &s.t.wDay, &s.t.wHour, &s.t.wMinute,
                     &s.traeBalance, &s.traeQuota, &s.traeExpiring,
                     &s.traeExpireMs, &s.wbEndMs, &s.wbRemain, &s.wbBenefitRemain);
      if (n >= 10) { if (s.traeQuota > 0) loaded.push_back(s); }
    } else {
      int n = sscanf(line.c_str(), "%d-%d-%d %d:%d,%lf,%lf,%lf,%lld,%ld,%lld",
                     &s.t.wYear, &s.t.wMonth, &s.t.wDay, &s.t.wHour, &s.t.wMinute,
                     &s.traeBalance, &s.traeQuota, &s.traeExpiring,
                     &s.traeExpireMs, &s.wbCredits, &s.wbEndMs);
      if (n >= 9) { if (s.traeQuota > 0) loaded.push_back(s); }   // 旧记录没有 WorkBuddy 剩余，图表按无数据处理
    }
  }
  if (needMigrate && !loaded.empty()) WriteAllCsv(loaded);   // 顺手把表头/列改成新格式
  std::lock_guard<std::mutex> lock(g_mtx);
  if (loaded.size() > g_samples.size()) g_samples = loaded;
}

static bool QueryTraeUsage(CreditSample& s, bool& authFail, std::wstring& err) {
  authFail = false;
  std::wstring deviceId = DetectDeviceId();
  std::wstring appVersion = DetectAppVersion();
  std::string token = ReadCachedToken();
  if (token.empty()) {
    std::wstring src2, err2;
    if (!FetchTokenFromTrae(token, src2, err2)) {
      err = L"拿不到 Trae 凭证（" + err2 + L"）";
      return false;
    }
    SaveCachedToken(token);
  }

  HttpResult st = HttpPostTrae(token, kTraeUsagePath, deviceId, appVersion);
  if (st.ok && (st.status == 401 || IsAuthFailure(st))) {
    std::string fresh;
    std::wstring src2, err2;
    if (FetchTokenFromTrae(fresh, src2, err2)) {
      SaveCachedToken(fresh);
      st = HttpPostTrae(fresh, kTraeUsagePath, deviceId, appVersion);
      if (st.ok && (st.status == 401 || IsAuthFailure(st))) {
        authFail = true;
        err = L"Trae 登录态已失效（刷新后仍 401）";
        return false;
      }
    } else {
      // Trae 没开或者拿不到新 token：不弹窗，只记录失败
      err = L"Trae 登录态失效且无法自动刷新（" + err2 + L"）";
      return false;
    }
  }
  if (!st.ok) { err = st.error; return false; }
  if (st.status != 200) {
    err = L"Trae 用量查询失败（HTTP " + std::to_wstring(st.status) + L"）";
    return false;
  }

  double bal = 0, quota = 0, exp = 0;
  long long expMs = 0;
  if (!JsonDouble(st.body, "total_balance", bal) || !JsonDouble(st.body, "total_quota", quota)) {
    err = L"Trae 响应里没有余额字段";
    return false;
  }
  JsonDouble(st.body, "expiring_soon_credits", exp);
  JsonLL(st.body, "earliest_expire_time_ms", expMs);
  s.traeBalance = bal;
  s.traeQuota = quota;
  s.traeExpiring = exp;
  s.traeExpireMs = expMs;

  // 解析积分包明细：剩余 = credits_limit - usage.credits_amount，按到期时间升序取前 5
  std::vector<std::string> objs;
  std::vector<ExpireItem> packs;
  if (JsonArrayObjects(st.body, "user_entitlement_pack_list", objs)) {
    for (const auto& o : objs) {
      double limit = 0;
      long long eSec = 0;
      long long status = 0;
      if (!JsonDouble(o, "credits_limit", limit) || limit < 0.01) continue;   // 无积分额度（如「免费」权益）跳过
      JsonLL(o, "expire_time", eSec);
      if (!JsonLL(o, "status", status) || status != 1) continue;
      double used = 0;
      JsonDouble(o, "credits_amount", used);
      double remain = limit - used;
      if (remain < 0.01) continue;                                            // 已用完的包不用展示
      ExpireItem it;
      std::string nm;
      if (!JsonString(o, "group_name", nm) || nm.empty()) JsonString(o, "display_desc", nm);
      it.name = Utf8ToWide(nm);
      it.remain = remain;
      it.limit = limit;
      it.expireSec = eSec;
      packs.push_back(it);
    }
    std::sort(packs.begin(), packs.end(),
              [](const ExpireItem& a, const ExpireItem& b) { return a.expireSec < b.expireSec; });
    if (packs.size() > 5) packs.resize(5);
  }
  s.traePacks = packs;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_traePacks = packs;
  }
  return true;
}

static bool QueryWbCredits(CreditSample& s, bool& authFail, std::wstring& err) {
  authFail = false;
  WbAuth auth;
  std::wstring aerr;
  if (!WbFetchAuth(auth, aerr)) {
    // 客户端装了但拿不到凭证 => 大概率登出了；客户端都没装就不弹窗
    authFail = !WbExePath().empty();
    err = aerr;
    return false;
  }
  // 1) 原有签到活动状态（活动截止时间，仅用于兜底文案）
  HttpResult st = WbPost(auth, kWbStatusPath);
  if (st.ok && st.status == 401) {
    if (WbFetchAuth(auth, aerr)) st = WbPost(auth, kWbStatusPath);
  }
  if (!st.ok) { err = st.error; return false; }
  if (st.status != 200) {
    authFail = (st.status == 401);
    err = authFail ? L"WorkBuddy 登录态已失效（401）"
                   : L"WorkBuddy 查询失败（HTTP " + std::to_wstring(st.status) + L"）";
    return false;
  }
  long credits = 0;
  std::string endtime;
  JsonLong(st.body, "total_credits", credits);
  JsonString(st.body, "end_time", endtime);
  s.wbCredits = credits;
  s.wbEndMs = WbEndTimeToMs(endtime);

  // 2) 网页版同款：真实剩余积分 + 分组汇总
  HttpResult sum = WbPost(auth, kWbSummaryPath);
  if (sum.ok && sum.status == 401) {
    if (WbFetchAuth(auth, aerr)) sum = WbPost(auth, kWbSummaryPath);
  }
  if (sum.ok && sum.status == 200) {
    double remain = 0;
    if (JsonAnyDouble(sum.body, "TotalCredits", remain) && remain >= 0) {
      s.wbRemain = remain;
      // 平台奖励分组剩余
      std::vector<std::string> groups;
      if (JsonArrayObjects(sum.body, "CreditGroups", groups)) {
        for (const auto& g : groups) {
          std::string kind;
          JsonString(g, "Kind", kind);
          if (kind == "benefit") {
            double br = 0;
            if (JsonAnyDouble(g, "CycleRemainCapacity", br)) s.wbBenefitRemain = br;
          }
        }
      }
    }
  }

  // 3) 网页版同款：逐包明细（Status 0=有效期内），按到期时间升序取前 5
  std::string pkBody = std::string("{\"PageNumber\":1,\"PageSize\":200,")
                     + "\"Status\":[0,1,2,3],\"OnlyValidPeriod\":true,"
                       "\"IsDisplayTotalInfo\":true,\"PackageCodes\":"
                     + kWbBenefitCodes + "}";
  HttpResult pk = WbPostBody(auth, kWbFreePkgsPath, pkBody);
  if (pk.ok && pk.status == 401) {
    if (WbFetchAuth(auth, aerr)) pk = WbPostBody(auth, kWbFreePkgsPath, pkBody);
  }
  if (pk.ok && pk.status == 200) {
    std::vector<std::string> accts;
    std::vector<ExpireItem> packs;
    if (JsonArrayObjects(pk.body, "Accounts", accts)) {
      for (const auto& a : accts) {
        long long status = -1;
        JsonLL(a, "Status", status);
        double remain = 0, total = 0;
        JsonAnyDouble(a, "CapacityRemainPrecise", remain);
        JsonAnyDouble(a, "CapacitySizePrecise", total);
        if (status != 0 || remain < 0.01) continue;   // 只留有效期内且还有剩的包
        ExpireItem it;
        std::string reason, pname;
        // 来源写在 AccountAttributes[{Key:grantReason,Value:...}] 里，逐个属性解析
        std::vector<std::string> attrs;
        if (JsonArrayObjects(a, "AccountAttributes", attrs)) {
          for (const auto& at : attrs) {
            std::string k, v;
            JsonString(at, "Key", k);
            JsonString(at, "Value", v);
            if (k == "grantReason" && !v.empty()) { reason = v; break; }
          }
        }
        JsonString(a, "PackageName", pname);
        it.name = Utf8ToWide(reason.empty() ? pname : reason);
        it.remain = remain;
        it.limit = total;
        std::string et;
        JsonString(a, "ExpiredTime", et);
        long long ms = WbEndTimeToMs(et);
        if (!ms) { JsonString(a, "CycleEndTime", et); ms = WbEndTimeToMs(et); }
        it.expireSec = ms / 1000;
        packs.push_back(it);
      }
      std::sort(packs.begin(), packs.end(),
                [](const ExpireItem& a, const ExpireItem& b) { return a.expireSec < b.expireSec; });
      if (packs.size() > 5) packs.resize(5);
    }
    if (!packs.empty()) {
      s.wbExpireMs = packs[0].expireSec * 1000LL;
      s.wbPacks = packs;
    }
  }
  return true;
}

static CreditSample g_lastSample;              // 两侧最近一次查到的值，用来合并成一条记录
static bool g_haveTrae = false, g_haveWb = false;
static volatile LONG g_traeQBusy = 0, g_wbQBusy = 0;

// 只查一侧（Trae 或 WorkBuddy）：查到的值和另一侧最近一次的值合并后入库
static bool DoSideQuery(bool trae) {
  CreditSample s;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    s = g_lastSample;
  }
  SYSTEMTIME now;
  GetLocalTime(&now);
  s.t = now;

  bool authFail = false;
  std::wstring err;
  bool ok = trae ? QueryTraeUsage(s, authFail, err) : QueryWbCredits(s, authFail, err);

  // 登录失效提醒：置顶弹窗，每轮失效只提醒一次
  if (authFail && trae && !g_warnedTrae) {
    g_warnedTrae = true;
    std::lock_guard<std::mutex> lock(g_mtx);
    g_authWarnText = L"Trae 的登录态已失效，查不到剩余积分了。\n\n"
                     L"请打开 Trae 重新登录，之后会自动恢复查询。";
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_AUTHWARN, 0, 0);
  }
  if (authFail && !trae && !g_warnedWb) {
    g_warnedWb = true;
    std::lock_guard<std::mutex> lock(g_mtx);
    g_authWarnText = L"WorkBuddy 的登录态已失效，查不到剩余积分了。\n\n"
                     L"请打开 WorkBuddy 客户端重新登录，之后会自动恢复查询。";
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_AUTHWARN, 0, 0);
  }

  if (!ok) {
    std::wstring who = trae ? L"Trae" : L"WorkBuddy";
    LogLine(L"[监控] " + who + L" 查询失败：" + err);
    std::lock_guard<std::mutex> lock(g_mtx);
    g_usageText = who + L" 查询失败：" + err;
    if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
    return false;
  }

  bool haveTrae, haveWb;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_lastSample = s;
    if (trae) { g_haveTrae = true; g_warnedTrae = false; }
    else      { g_haveWb = true;   g_warnedWb = false; }
    haveTrae = g_haveTrae;
    haveWb = g_haveWb;
  }
  // 两侧都拿到过数据、且这条记录里两侧都不是空值才落盘/入库，避免出现假的 0
  bool rowOk = haveTrae && haveWb && s.traeQuota > 0 && (s.wbRemain > 0 || s.wbCredits > 0);
  if (rowOk) AppendCsv(s);

  std::wstring expireText, usageText;
  COLORREF col = RGB(110, 110, 110);

  long long nowMs = SysTimeToUnixMs(now);
  long long best = 0;
  bool traeWins = false;
  if (s.traeExpireMs > nowMs && (best == 0 || s.traeExpireMs < best)) { best = s.traeExpireMs; traeWins = true; }
  if (s.wbExpireMs > nowMs && (best == 0 || s.wbExpireMs < best)) { best = s.wbExpireMs; traeWins = false; }
  if (best > 0) {
    int daysLeft = (int)((best - nowMs) / 86400000LL);
    wchar_t buf[180];
    if (traeWins) {
      swprintf(buf, 180, L"最快过期：Trae %ls 积分将于 %ls 到期",
               FmtAmount(s.traeExpiring).c_str(), MsToDate(best).c_str());
    } else {
      double wbFirstRemain = s.wbPacks.empty() ? 0 : s.wbPacks[0].remain;
      swprintf(buf, 180, L"最快过期：WorkBuddy %ls 积分将于 %ls 到期",
               FmtAmount(wbFirstRemain).c_str(), MsToDate(best).c_str());
    }
    expireText = buf;
    col = (daysLeft <= 7) ? RGB(192, 57, 43) : RGB(200, 110, 0);
    expireText += L"（点击看明细）";
  } else {
    expireText = L"最快过期：两边暂时都没有到期时间";
  }

  std::wstring summary = L"Trae 余额 " +
      (haveTrae ? FmtAmount(s.traeBalance) + L" / " + FmtAmount(s.traeQuota) : L"未知");
  if (haveWb && s.wbRemain > 0) {
    summary += L" ｜ WorkBuddy 剩余 " + FmtAmount(s.wbRemain);
    if (s.wbBenefitRemain > 0) summary += L"（奖励 " + FmtAmount(s.wbBenefitRemain) + L"）";
  } else if (haveWb) {
    summary += L" ｜ WorkBuddy 积分 " + std::to_wstring(s.wbCredits);
  } else {
    summary += L" ｜ WorkBuddy 未知";
  }
  usageText = summary + L" ｜ 更新 " +
              (now.wHour < 10 ? L"0" : L"") + std::to_wstring(now.wHour) + L":" +
              (now.wMinute < 10 ? L"0" : L"") + std::to_wstring(now.wMinute);
  LogLine(L"[监控] " + usageText);

  {
    std::lock_guard<std::mutex> lock(g_mtx);
    if (rowOk) g_samples.push_back(s);
    if (trae) g_traePacks = s.traePacks;
    else      g_wbPacks = s.wbPacks;
    g_expireText = expireText;
    g_usageText = usageText;
    g_expireColor = col;
  }
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
  return true;
}

// 两侧各查一次（启动时、手动「查询余额」用）
static bool DoCreditSample() {
  bool a = DoSideQuery(true);
  bool b = DoSideQuery(false);
  return a || b;
}


// 0~7 分钟随机延迟，毫秒精度（不是整分钟跳）
static ULONGLONG SampleJitter() {
  static bool seeded = false;
  if (!seeded) { srand((unsigned)GetTickCount()); seeded = true; }
  ULONGLONG r = ((ULONGLONG)(rand() & 0x7FFF) << 15) | (ULONGLONG)(rand() & 0x7FFF);
  return r % (7ULL * 60000ULL + 1);
}

// 下一次查询的间隔：成功 15 分钟 / 失败 5 分钟，各自再叠一次随机抖动
static ULONGLONG NextQueryDelay(bool ok) {
  return (ok ? 900000ULL : 300000ULL) + SampleJitter();
}

static void LogNextQuery(const wchar_t* who, ULONGLONG ms) {
  LogLine(std::wstring(L"[监控] 下次") + who + L"查询：" + std::to_wstring(ms / 60000ULL) + L" 分 " +
          std::to_wstring((ms / 1000ULL) % 60ULL) + L" 秒（" + std::to_wstring(ms) + L" ms）后");
}

static DWORD WINAPI SampleProc(LPVOID) {
  bool ok = DoCreditSample();
  // 两侧各自重新排期，各用一个独立随机值
  ULONGLONG d1 = NextQueryDelay(ok), d2 = NextQueryDelay(ok);
  g_nextTraeTick = GetTickCount64() + d1;
  g_nextWbTick   = GetTickCount64() + d2;
  LogNextQuery(L" Trae ", d1);
  LogNextQuery(L" WorkBuddy ", d2);
  InterlockedExchange(&g_sampleBusy, 0);
  return 0;
}

// 只查 Trae 的计时线
static DWORD WINAPI TraeQueryProc(LPVOID) {
  bool ok = DoSideQuery(true);
  ULONGLONG delay = NextQueryDelay(ok);
  g_nextTraeTick = GetTickCount64() + delay;
  LogNextQuery(L" Trae ", delay);
  InterlockedExchange(&g_traeQBusy, 0);
  return 0;
}

// 只查 WorkBuddy 的计时线
static DWORD WINAPI WbQueryProc(LPVOID) {
  bool ok = DoSideQuery(false);
  ULONGLONG delay = NextQueryDelay(ok);
  g_nextWbTick = GetTickCount64() + delay;
  LogNextQuery(L" WorkBuddy ", delay);
  InterlockedExchange(&g_wbQBusy, 0);
  return 0;
}

static void StartTraeQuery() { StartThread(TraeQueryProc, &g_traeQBusy); }
static void StartWbQuery()   { StartThread(WbQueryProc, &g_wbQBusy); }

// 手动「查询余额」：立刻查一次，结果写进 credit_history.csv（数据库），并刷新顶部余额与走势图
static void StartManualQuery() {
  if (!StartThread(SampleProc, &g_sampleBusy)) return;   // 正在查，忽略这次点击
  if (g_hBtnQuery) EnableWindow(g_hBtnQuery, FALSE);
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_usageText = L"正在查询余额…";
  }
  if (g_hwnd) PostMessageW(g_hwnd, WM_APP_REFRESH, 0, 0);
}

// ---------------------------------------------------------------- 积分走势图

// ---- 图表几何：绘制与命中检测共用一套映射，避免坐标不一致 ----
struct ChartGeom { int mL = 0, mT = 0, plotW = 0, plotH = 0; double maxV = 1; bool hasWbRemain = false;
                   long long tMin = 0, tMax = 0; };
static void ChartLayout(const RECT& rc, const std::vector<CreditSample>& snap, ChartGeom& g) {
  g.mL = S(64);
  int mR = S(20), mB = S(40);
  g.mT = S(46);
  g.plotW = rc.right - g.mL - mR;
  g.plotH = rc.bottom - g.mT - mB;
  double maxV = 0;
  bool hasWbRemain = false;
  g.tMin = 0; g.tMax = 0;
  for (auto& p : snap) {
    if (p.traeQuota > maxV) maxV = p.traeQuota;
    if (p.traeBalance > maxV) maxV = p.traeBalance;
    if (p.wbRemain > 0) { hasWbRemain = true; if (p.wbRemain > maxV) maxV = p.wbRemain; }
    long long ms = SysTimeToUnixMs(p.t);
    if (g.tMin == 0 || ms < g.tMin) g.tMin = ms;
    if (ms > g.tMax) g.tMax = ms;
  }
  if (maxV <= 0) maxV = 1;
  g.maxV = maxV * 1.08;
  g.hasWbRemain = hasWbRemain;
}
// X 轴按真实时间定位：中间停采几小时，就空出对应宽度，而不是把点均匀摊开
static int ChartX(const ChartGeom& g, long long ms) {
  if (g.tMax <= g.tMin) return g.mL + g.plotW / 2;
  double f = (double)(ms - g.tMin) / (double)(g.tMax - g.tMin);
  if (f < 0) f = 0;
  if (f > 1) f = 1;
  return g.mL + (int)(f * (double)g.plotW);
}
static int ChartY(const ChartGeom& g, double v) {
  return g.mT + g.plotH - (int)(v / g.maxV * (double)g.plotH);
}

// 悬浮命中的样本（仅图表窗口使用）：0=Trae 余额 1=WorkBuddy 剩余
static int  g_hoverIdx    = -1;
static int  g_hoverSeries = 0;

// 时间范围筛选（仅图表窗口使用）
static int g_chartRange = 2;   // 0=3小时 1=12小时 2=24小时 3=3天 4=7天 5=1个月 6=全部
static const wchar_t* kRangeNames[] = { L"3小时", L"12小时", L"24小时", L"3天", L"7天", L"1个月", L"全部" };
static const int kRangeCount = 7;

static ULONGLONG FtU(const FILETIME& f) {
  ULARGE_INTEGER u;
  u.LowPart = f.dwLowDateTime;
  u.HighPart = f.dwHighDateTime;
  return u.QuadPart;
}
// 按当前选中的范围过滤样本
static std::vector<CreditSample> ChartView(const std::vector<CreditSample>& snap) {
  std::vector<CreditSample> v;
  if (g_chartRange < 0 || g_chartRange >= kRangeCount - 1) { v = snap; return v; }   // 全部
  static const ULONGLONG kSpans[] = {
    3ULL * 3600, 12ULL * 3600, 24ULL * 3600,          // 秒
    3ULL * 24 * 3600, 7ULL * 24 * 3600, 30ULL * 24 * 3600
  };
  ULONGLONG span = kSpans[g_chartRange] * 10000000ULL;   // 100ns 单位
  SYSTEMTIME now;
  GetLocalTime(&now);
  FILETIME nf;
  SystemTimeToFileTime(&now, &nf);
  ULONGLONG nowU = FtU(nf);
  for (const auto& p : snap) {
    FILETIME pf;
    if (!SystemTimeToFileTime(&p.t, &pf)) continue;
    ULONGLONG t = FtU(pf);
    if (t <= nowU && nowU - t <= span) v.push_back(p);
  }
  return v;
}
// 范围按钮矩形
static RECT ChartRangeRect(int k) {
  int bw = S(58), bh = S(28), gap = S(5);
  RECT r = { S(24) + k * (bw + gap), S(10), S(24) + k * (bw + gap) + bw, S(10) + bh };
  return r;
}

static LRESULT CALLBACK ChartWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdcPaint = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);
      // 双缓冲：整幅先画到内存位图再一次性贴上去，鼠标悬浮重绘时不会闪
      HDC hdc = CreateCompatibleDC(hdcPaint);
      HBITMAP bmpBuf = CreateCompatibleBitmap(hdcPaint, rc.right > 0 ? rc.right : 1,
                                                         rc.bottom > 0 ? rc.bottom : 1);
      HBITMAP bmpOld = (HBITMAP)SelectObject(hdc, bmpBuf);
      FillRect(hdc, &rc, (HBRUSH)GetStockObject(WHITE_BRUSH));

      std::vector<CreditSample> snap;
      {
        std::lock_guard<std::mutex> lock(g_mtx);
        snap = g_samples;
      }
      snap = ChartView(snap);   // 应用时间范围筛选

      HFONT font = CreateFontW(FS(-13), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
      HFONT fontOld = (HFONT)SelectObject(hdc, font);
      SetBkMode(hdc, TRANSPARENT);

      // 时间范围选择按钮（放在最上面，数据为空时也能切换）
      for (int k = 0; k < kRangeCount; ++k) {
        RECT r = ChartRangeRect(k);
        bool sel = (k == g_chartRange);
        HBRUSH bg = CreateSolidBrush(sel ? RGB(32, 102, 220) : RGB(242, 242, 242));
        HBRUSH fr = CreateSolidBrush(sel ? RGB(32, 102, 220) : RGB(200, 200, 200));
        FillRect(hdc, &r, bg);
        FrameRect(hdc, &r, fr);
        DeleteObject(bg);
        DeleteObject(fr);
        SetTextColor(hdc, sel ? RGB(255, 255, 255) : RGB(70, 70, 70));
        DrawTextW(hdc, kRangeNames[k], -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
      }

      const int mB = S(40);
      if (snap.empty() || rc.right - S(64) - S(20) <= 10 || rc.bottom - S(46) - S(40) <= 10) {
        SetTextColor(hdc, RGB(120, 120, 120));
        RECT trc = { S(64), S(46), S(64) + 420, S(46) + 40 };
        DrawTextW(hdc, L"当前范围还没有数据：换个范围或等下一轮采样。", -1, &trc, DT_SINGLELINE);
        SelectObject(hdc, fontOld);
        DeleteObject(font);
        BitBlt(hdcPaint, 0, 0, rc.right, rc.bottom, hdc, 0, 0, SRCCOPY);
        SelectObject(hdc, bmpOld);
        DeleteObject(bmpBuf);
        DeleteDC(hdc);
        EndPaint(hwnd, &ps);
        return 0;
      }
      ChartGeom geo;
      ChartLayout(rc, snap, geo);
      const int mL = geo.mL, mT = geo.mT;
      int plotW = geo.plotW, plotH = geo.plotH;
      double maxV = geo.maxV;

      auto xPos = [&](size_t i) -> int { return ChartX(geo, SysTimeToUnixMs(snap[i].t)); };
      auto yPos = [&](double v) -> int { return ChartY(geo, v); };

      HPEN gridPen = CreatePen(PS_SOLID, S(1), RGB(225, 225, 225));
      HPEN axisPen = CreatePen(PS_SOLID, S(1), RGB(150, 150, 150));
      HPEN traePen = CreatePen(PS_SOLID, S(2), RGB(32, 102, 220));
      HPEN wbRemPen= CreatePen(PS_SOLID, S(2), RGB(230, 126, 0));
      HPEN seriesPens[2] = { traePen, wbRemPen };
      const COLORREF seriesColors[2] = { RGB(32, 102, 220), RGB(230, 126, 0) };
      const wchar_t* seriesNames[2] = { L"Trae 余额", L"WorkBuddy 剩余" };

      // 横向网格 + Y 轴刻度
      SelectObject(hdc, gridPen);
      SetTextColor(hdc, RGB(130, 130, 130));
      for (int g = 0; g <= 4; ++g) {
        double v = maxV * g / 4.0;
        int y = yPos(v);
        MoveToEx(hdc, mL, y, NULL);
        LineTo(hdc, mL + plotW, y);
        wchar_t lab[24];
        swprintf(lab, 24, L"%d", (int)(v + 0.5));
        RECT lr = { 0, y - S(9), mL - S(6), y + S(9) };
        DrawTextW(hdc, lab, -1, &lr, DT_SINGLELINE | DT_RIGHT | DT_VCENTER);
      }

      // 轴
      SelectObject(hdc, axisPen);
      MoveToEx(hdc, mL, mT, NULL); LineTo(hdc, mL, mT + plotH);
      MoveToEx(hdc, mL, mT + plotH, NULL); LineTo(hdc, mL + plotW, mT + plotH);

      // X 轴时间标签（最多 8 个，按时间均分取最近的样本，互相挤压的自动省略）
      size_t n = snap.size();
      size_t labelCount = n < 8 ? n : 8;
      // 跨度不到一天时刻度只显示时分，避免每格都是同一个日期
      bool hourOnly = (geo.tMax - geo.tMin) <= 24LL * 3600 * 1000;
      struct LabItem { RECT r; wchar_t text[32]; };
      std::vector<LabItem> labs;
      for (size_t k = 0; k < labelCount; ++k) {
        double f = (labelCount == 1) ? 0.5 : (double)k / (double)(labelCount - 1);
        long long target = geo.tMin + (long long)(f * (double)(geo.tMax - geo.tMin));
        size_t idx = 0;
        long long bestD = -1;
        for (size_t i = 0; i < n; ++i) {
          long long d = SysTimeToUnixMs(snap[i].t) - target;
          if (d < 0) d = -d;
          if (bestD < 0 || d < bestD) { bestD = d; idx = i; }
        }
        const CreditSample& p = snap[idx];
        LabItem it;
        it.text[0] = 0;
        if (hourOnly) swprintf(it.text, 32, L"%02d:%02d", p.t.wHour, p.t.wMinute);
        else          swprintf(it.text, 32, L"%02d-%02d %02d时", p.t.wMonth, p.t.wDay, p.t.wHour);
        int x = xPos(idx);
        it.r.left = x - S(60); it.r.right = x + S(60);
        it.r.top = mT + plotH + S(6); it.r.bottom = mT + plotH + S(26);
        // 首尾标签居中会伸出窗口边缘，整体平移回可视区内
        LONG shift = 0;
        if (it.r.right > rc.right - S(2)) shift = it.r.right - (rc.right - S(2));
        if (it.r.left - shift < S(2))     shift = it.r.left - S(2);
        if (shift) { it.r.left -= shift; it.r.right -= shift; }
        labs.push_back(it);
      }
      LONG lastLeft = 1000000;
      for (size_t i = labs.size(); i-- > 0; ) {
        if (labs[i].r.right > lastLeft - S(6)) continue;   // 和右边那个挤在一起就跳过
        DrawTextW(hdc, labs[i].text, -1, &labs[i].r, DT_SINGLELINE | DT_CENTER);
        lastLeft = labs[i].r.left;
      }

      // 两条曲线（每个采样点画一个圆点，鼠标可悬浮查看）
      // sIdx：0=Trae 余额（蓝） 1=WorkBuddy 剩余（橙，仅有数据时画）
      auto drawSeries = [&](int sIdx) {
        COLORREF col = seriesColors[sIdx];
        SelectObject(hdc, seriesPens[sIdx]);
        std::vector<POINT> pts;
        pts.reserve(n);
        int start = 0;
        if (sIdx == 1) {
          // WorkBuddy 剩余是后来才记录的字段，旧样本没有该数据，从第一条有效样本开始画
          while (start < (int)n && snap[start].wbRemain <= 0) ++start;
        }
        for (int i = start; i < (int)n; ++i) {
          double v = sIdx == 0 ? snap[i].traeBalance : snap[i].wbRemain;
          pts.push_back({ xPos(i), yPos(v) });
        }
        if (pts.empty()) return;
        if (pts.size() == 1) {
          RECT pr = { pts[0].x - S(2), pts[0].y - S(2), pts[0].x + S(2), pts[0].y + S(2) };
          HBRUSH b = CreateSolidBrush(col);
          FillRect(hdc, &pr, b);
          DeleteObject(b);
        } else {
          Polyline(hdc, pts.data(), (int)pts.size());
        }
        // 数据点圆点（白描边，压在折线上）
        int r = S(3);
        if (pts.size() <= 60 || (pts.size() > 1 && pts[1].x - pts[0].x >= r * 2 + 2)) {
          HBRUSH b = CreateSolidBrush(col);
          HPEN wp = CreatePen(PS_SOLID, S(1), RGB(255, 255, 255));
          HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
          HPEN op = (HPEN)SelectObject(hdc, wp);
          for (auto& q : pts) Ellipse(hdc, q.x - r, q.y - r, q.x + r, q.y + r);
          SelectObject(hdc, ob);
          SelectObject(hdc, op);
          DeleteObject(b);
          DeleteObject(wp);
        }
      };
      drawSeries(0);
      if (geo.hasWbRemain) drawSeries(1);

      // 悬浮提示框：跟随命中的数据点
      if (g_hoverIdx >= 0 && (size_t)g_hoverIdx < n) {
        const CreditSample& p = snap[g_hoverIdx];
        int sIdx = g_hoverSeries;
        double v = sIdx == 0 ? p.traeBalance : p.wbRemain;
        int px = xPos(g_hoverIdx), py = yPos(v);
        wchar_t l1[64], l2[64];
        swprintf(l1, 64, L"%ls  %02d-%02d %02d:%02d",
                 seriesNames[sIdx], p.t.wMonth, p.t.wDay, p.t.wHour, p.t.wMinute);
        swprintf(l2, 64, L"%ls 积分", FmtAmount(v).c_str());
        int bw = S(220), bh = S(52);
        int bx = px + S(14), by = py - bh - S(12);
        if (bx + bw > rc.right - S(4)) bx = px - bw - S(14);
        if (bx < S(4)) bx = S(4);
        if (by < S(4)) by = py + S(14);
        RECT box = { bx, by, bx + bw, by + bh };
        HBRUSH bg = CreateSolidBrush(RGB(252, 252, 252));
        HBRUSH fr = CreateSolidBrush(RGB(170, 170, 170));
        FillRect(hdc, &box, bg);
        FrameRect(hdc, &box, fr);
        DeleteObject(bg);
        DeleteObject(fr);
        SetTextColor(hdc, RGB(60, 60, 60));
        RECT t1r = { bx + S(10), by + S(6), bx + bw - S(10), by + S(26) };
        DrawTextW(hdc, l1, -1, &t1r, DT_SINGLELINE | DT_END_ELLIPSIS);
        SetTextColor(hdc, RGB(20, 20, 20));
        SelectObject(hdc, g_fontBody);
        RECT t2r = { bx + S(10), by + S(26), bx + bw - S(10), by + bh - S(4) };
        DrawTextW(hdc, l2, -1, &t2r, DT_SINGLELINE);
        // 高亮命中的点
        HBRUSH b = CreateSolidBrush(seriesColors[sIdx]);
        HBRUSH ob = (HBRUSH)SelectObject(hdc, b);
        Ellipse(hdc, px - S(5), py - S(5), px + S(5), py + S(5));
        SelectObject(hdc, ob);
        DeleteObject(b);
      }

      // 图例（两项）：先把提示框用的大字体换回来，再按实际文字宽度排版
      SelectObject(hdc, font);
      SetTextColor(hdc, RGB(60, 60, 60));
      int itemW[2], totalW = 0;
      for (int k = 0; k < 2; ++k) {
        SIZE sz = { 0, 0 };
        GetTextExtentPoint32W(hdc, seriesNames[k], (int)wcslen(seriesNames[k]), &sz);
        itemW[k] = S(14) + S(6) + sz.cx + S(20);
        totalW += itemW[k];
      }
      int lx = rc.right - S(16) - totalW;
      if (lx < S(24)) lx = S(24);
      for (int k = 0; k < 2; ++k) {
        HBRUSH sw = CreateSolidBrush(seriesColors[k]);
        RECT bs = { lx, S(14), lx + S(14), S(26) };
        FillRect(hdc, &bs, sw);
        DeleteObject(sw);
        RECT ts = { lx + S(20), S(8), lx + itemW[k], S(32) };
        DrawTextW(hdc, seriesNames[k], -1, &ts, DT_SINGLELINE | DT_VCENTER);
        lx += itemW[k];
      }

      DeleteObject(gridPen);
      DeleteObject(axisPen);
      DeleteObject(traePen);
      DeleteObject(wbRemPen);
      SelectObject(hdc, fontOld);
      DeleteObject(font);
      BitBlt(hdcPaint, 0, 0, rc.right, rc.bottom, hdc, 0, 0, SRCCOPY);
      SelectObject(hdc, bmpOld);
      DeleteObject(bmpBuf);
      DeleteDC(hdc);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_LBUTTONDOWN: {
      // 点了顶部的时间范围按钮就切换范围重绘
      POINT pt = { (short)LOWORD(lParam), (short)HIWORD(lParam) };
      for (int k = 0; k < kRangeCount; ++k) {
        RECT r = ChartRangeRect(k);
        if (PtInRect(&r, pt)) {
          if (g_chartRange != k) {
            g_chartRange = k;
            g_hoverIdx = -1;
            InvalidateRect(hwnd, NULL, TRUE);
          }
          return 0;
        }
      }
      return 0;
    }
    case WM_MOUSEMOVE: {
      // 找鼠标附近的数据点（三条线里最近的），命中就画提示框
      int mx = (short)LOWORD(lParam), my = (short)HIWORD(lParam);
      std::vector<CreditSample> snap;
      {
        std::lock_guard<std::mutex> lock(g_mtx);
        snap = g_samples;
      }
      snap = ChartView(snap);   // 应用时间范围筛选
      RECT rc;
      GetClientRect(hwnd, &rc);
      ChartGeom geo;
      ChartLayout(rc, snap, geo);
      int hitIdx = -1;
      int hitSeries = 0;
      if (!snap.empty() && geo.plotW > 10 && geo.plotH > 10) {
        int bestD = S(12) * S(12);   // 命中半径 12px（平方距离比较）
        size_t n = snap.size();
        int nSeries = geo.hasWbRemain ? 2 : 1;
        for (size_t i = 0; i < n; ++i) {
          int x = ChartX(geo, SysTimeToUnixMs(snap[i].t));
          double vv[2] = { snap[i].traeBalance, snap[i].wbRemain };
          for (int t = 0; t < nSeries; ++t) {
            if (t == 1 && vv[1] <= 0) continue;   // 旧样本没有 WorkBuddy 剩余数据，不参与命中
            int y = ChartY(geo, vv[t]);
            int dx = mx - x, dy = my - y;
            int d = dx * dx + dy * dy;
            if (d <= bestD) { bestD = d; hitIdx = (int)i; hitSeries = t; }
          }
        }
      }
      bool changed = (hitIdx != g_hoverIdx) || (hitIdx >= 0 && hitSeries != g_hoverSeries);
      if (hitIdx >= 0) {
        // 开启鼠标离开追踪，移出后清掉提示框
        TRACKMOUSEEVENT te = { sizeof(te), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&te);
      }
      if (changed) {
        g_hoverIdx = hitIdx;
        g_hoverSeries = hitSeries;
        InvalidateRect(hwnd, NULL, FALSE);
      }
      return 0;
    }
    case WM_MOUSELEAVE:
      if (g_hoverIdx != -1) {
        g_hoverIdx = -1;
        InvalidateRect(hwnd, NULL, FALSE);
      }
      return 0;
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static HICON LoadAppIcon(int cx);
static HICON AppIcon();
static HICON AppIconSmall();

static void OpenChartWindow() {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ChartWndProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hIcon = AppIcon();
    wc.hIconSm = AppIconSmall();
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"AutoSignInChartWnd";
    RegisterClassExW(&wc);
    registered = true;
  }
  HWND existing = FindWindowW(L"AutoSignInChartWnd", NULL);
  if (existing) {
    ShowWindow(existing, SW_RESTORE);
    SetForegroundWindow(existing);
    InvalidateRect(existing, NULL, TRUE);
    return;
  }
  HWND h = CreateWindowExW(0, L"AutoSignInChartWnd", L"积分走势（15 分钟采样）",
                           WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, S(800), S(480),
                           NULL, NULL, GetModuleHandleW(NULL), NULL);
  ShowWindow(h, SW_SHOW);
  UpdateWindow(h);
}

// ---- 「最快过期」明细弹窗：点击主窗口第一行，展示 Trae 前 5 条积分包到期信息 ----
static LRESULT CALLBACK ExpDetailWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc;
      GetClientRect(hwnd, &rc);
      SetBkMode(hdc, TRANSPARENT);

      std::vector<ExpireItem> packs, wbPacks;
      double wbRemain = 0, wbBenefit = 0;
      {
        std::lock_guard<std::mutex> lock(g_mtx);
        packs = g_traePacks;
        wbPacks = g_wbPacks;
      }
      {
        std::lock_guard<std::mutex> lock(g_mtx);
        if (!g_samples.empty()) {
          wbRemain = g_samples.back().wbRemain;
          wbBenefit = g_samples.back().wbBenefitRemain;
        }
      }

      SelectObject(hdc, g_fontStatus);
      SetTextColor(hdc, RGB(20, 20, 20));
      RECT tr = { S(20), S(14), rc.right - S(20), S(14) + S(26) };
      DrawTextW(hdc, L"最快过期的积分（Trae 前 5 条）", -1, &tr, DT_SINGLELINE);

      SelectObject(hdc, g_fontBody);
      int y = S(52);
      if (packs.empty()) {
        SetTextColor(hdc, RGB(120, 120, 120));
        RECT r0 = { S(20), y, rc.right - S(20), y + S(40) };
        DrawTextW(hdc, L"暂无明细：等下一轮积分采样后自动填充。", -1, &r0, DT_SINGLELINE);
        y += S(30);
      }
      for (const auto& it : packs) {
        wchar_t line[160];
        swprintf(line, 160, L"%ls    %ls / %ls 积分    %ls 到期",
                 it.name.c_str(), FmtAmount(it.remain).c_str(),
                 FmtAmount(it.limit).c_str(), MsToDate(it.expireSec * 1000).c_str());
        SetTextColor(hdc, RGB(40, 40, 40));
        RECT r1 = { S(20), y, S(20) + S(360), y + S(24) };
        DrawTextW(hdc, line, -1, &r1, DT_SINGLELINE | DT_END_ELLIPSIS);
        y += S(28);
      }

      // WorkBuddy：网页版「平台奖励积分」同款明细
      y += S(18);
      SelectObject(hdc, g_fontStatus);
      SetTextColor(hdc, RGB(20, 20, 20));
      RECT tw = { S(20), y, rc.right - S(20), y + S(26) };
      DrawTextW(hdc, L"WorkBuddy 有效期内积分包（前 5 条）", -1, &tw, DT_SINGLELINE);
      y += S(38);
      SelectObject(hdc, g_fontBody);
      if (wbPacks.empty()) {
        SetTextColor(hdc, RGB(120, 120, 120));
        RECT r0 = { S(20), y, rc.right - S(20), y + S(40) };
        DrawTextW(hdc, L"暂无明细：等下一轮积分采样后自动填充。", -1, &r0, DT_SINGLELINE);
        y += S(30);
      }
      for (const auto& it : wbPacks) {
        wchar_t line[200];
        swprintf(line, 200, L"%ls    剩余 %ls / %ls 积分    %ls 到期",
                 it.name.c_str(), FmtAmount(it.remain).c_str(),
                 FmtAmount(it.limit).c_str(), MsToDate(it.expireSec * 1000).c_str());
        SetTextColor(hdc, RGB(40, 40, 40));
        RECT r1 = { S(20), y, S(20) + S(500), y + S(24) };
        DrawTextW(hdc, line, -1, &r1, DT_SINGLELINE | DT_END_ELLIPSIS);
        y += S(28);
      }
      y += S(12);
      SetTextColor(hdc, RGB(130, 130, 130));
      wchar_t foot[160];
      swprintf(foot, 160, L"WorkBuddy 总剩余 %ls 积分（其中平台奖励 %ls）｜数据随每 15 分钟采样更新。",
               FmtAmount(wbRemain).c_str(), FmtAmount(wbBenefit).c_str());
      RECT r2 = { S(20), y, rc.right - S(20), y + S(40) };
      DrawTextW(hdc, foot, -1, &r2, DT_SINGLELINE | DT_END_ELLIPSIS);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void OpenExpireDetail() {
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = ExpDetailWndProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.hIcon = AppIcon();
    wc.hIconSm = AppIconSmall();
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(WHITE_BRUSH);
    wc.lpszClassName = L"AutoSignInExpWnd";
    RegisterClassExW(&wc);
    registered = true;
  }
  size_t n, nw;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    n = g_traePacks.size();
    nw = g_wbPacks.size();
  }
  int h = S(240) + (int)(n + nw) * S(28);
  HWND existing = FindWindowW(L"AutoSignInExpWnd", NULL);
  if (existing) {
    // 行数可能变了，按新行数调整尺寸后重画
    SetWindowPos(existing, HWND_TOPMOST, 0, 0, S(680), h, SWP_NOMOVE | SWP_SHOWWINDOW);
    InvalidateRect(existing, NULL, TRUE);
    SetForegroundWindow(existing);
    return;
  }
  HWND h2 = CreateWindowExW(WS_EX_TOPMOST, L"AutoSignInExpWnd", L"最快过期明细",
                            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, S(680), h,
                            NULL, NULL, GetModuleHandleW(NULL), NULL);
  ShowWindow(h2, SW_SHOW);
  UpdateWindow(h2);
}

// ---------------------------------------------------------------- 洛谷打卡
//
// 洛谷首页的「打卡」：GET / 拿到带 name="punch" 的卡片和隐藏的 verify 值，
// 然后 POST /index/ajax_punch（表单 verify=...），返回 {"code":200,...}。
// 首页对非浏览器 UA 会先返回一段设置 C3VK Cookie 的脚本，这时补上 Cookie 再请求一次。
// 凭证用浏览器里登录态的 Cookie（__client_id + _uid），存在 exe 同目录 luogu.txt。

static const wchar_t* kLgHost = L"www.luogu.com.cn";
static const wchar_t* kLgPunchPath = L"/index/ajax_punch";
static const char* kLgUserAgent =
  "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/157.0.0.0 Safari/537.36";

static std::wstring LuoguCookiePath() { return ExeDir() + L"\\luogu.txt"; }

static std::string TrimCookieText(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n\"");
  size_t b = s.find_last_not_of(" \t\r\n\"");
  if (a == std::string::npos) return "";
  return s.substr(a, b - a + 1);
}

// 只保留 a=b; c=d 形式：去换行、去引号、去可能粘进来的 "Cookie:" 前缀
static std::string NormalizeCookie(std::string s) {
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\r' || s[i] == '\n' || s[i] == '\t') s[i] = ' ';
  }
  s = TrimCookieText(s);
  if (s.size() > 7 && _strnicmp(s.c_str(), "cookie:", 7) == 0) {
    s = TrimCookieText(s.substr(7));
  }
  return s;
}

static std::string LoadLuoguCookie() {
  return NormalizeCookie(ReadFileBytes(LuoguCookiePath()));
}

static void SaveLuoguCookie(const std::string& cookie) {
  WriteFileBytes(LuoguCookiePath(), NormalizeCookie(cookie));
}

// 允许直接把浏览器「Copy as cURL」的整段命令粘进来：取出里面的 cookie 头
static std::string ExtractCookieFromInput(const std::string& raw) {
  std::string s;
  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    s += (c == '\r' || c == '\n' || c == '\t') ? ' ' : c;
  }

  // 逐个引号段找以 cookie: 开头的那一段（cURL 里 -H 'cookie: ...'）
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\'' && s[i] != '"') continue;
    char q = s[i];
    size_t e = s.find(q, i + 1);
    if (e == std::string::npos) break;
    std::string seg = TrimCookieText(s.substr(i + 1, e - i - 1));
    std::string low = seg;
    for (size_t k = 0; k < low.size(); ++k) low[k] = (char)tolower((unsigned char)low[k]);
    if (low.compare(0, 7, "cookie:") == 0) return TrimCookieText(seg.substr(7));
    i = e;
  }

  // 没有引号的写法：cookie: a=b; c=d
  std::string lowAll = s;
  for (size_t k = 0; k < lowAll.size(); ++k) lowAll[k] = (char)tolower((unsigned char)lowAll[k]);
  size_t h = lowAll.find("cookie:");
  if (h != std::string::npos) {
    std::string v = s.substr(h + 7);
    size_t cut = v.find_first_of("\"'");
    if (cut != std::string::npos) v = v.substr(0, cut);
    v = TrimCookieText(v);
    if (v.find('=') != std::string::npos) return v;
  }
  return NormalizeCookie(raw);
}

static bool HasLuoguCookie() {
  std::string c = LoadLuoguCookie();
  return c.find("__client_id") != std::string::npos && c.find("_uid") != std::string::npos;
}

static std::string CookieValue(const std::string& cookie, const char* name) {
  std::string pat = std::string(name) + "=";
  size_t p = 0;
  while ((p = cookie.find(pat, p)) != std::string::npos) {
    bool head = (p == 0) || cookie[p - 1] == ' ' || cookie[p - 1] == ';';
    if (head) {
      size_t b = p + pat.size(), e = b;
      while (e < cookie.size() && cookie[e] != ';' && cookie[e] != ' ') ++e;
      return cookie.substr(b, e - b);
    }
    p += pat.size();
  }
  return "";
}

// 把 cookie 里同名项换成新值（没有就追加）
static std::string SetCookieValue(const std::string& cookie, const std::string& name, const std::string& val) {
  std::string out;
  size_t p = 0;
  while (p <= cookie.size()) {
    size_t e = cookie.find(';', p);
    std::string item = cookie.substr(p, (e == std::string::npos ? cookie.size() : e) - p);
    std::string t = TrimCookieText(item);
    if (!t.empty()) {
      size_t eq = t.find('=');
      std::string k = TrimCookieText(eq == std::string::npos ? t : t.substr(0, eq));
      if (k != name) out += (out.empty() ? "" : "; ") + t;
    }
    if (e == std::string::npos) break;
    p = e + 1;
  }
  out += (out.empty() ? "" : "; ") + name + "=" + val;
  return out;
}

// 首页 JS 挑战里的 C3VK=xxxx
static std::string FindC3VK(const std::string& body) {
  size_t p = body.find("C3VK=");
  if (p == std::string::npos) return "";
  p += 5;
  size_t b = p;
  while (p < body.size() && (isalnum((unsigned char)body[p]) || body[p] == '_' || body[p] == '-')) ++p;
  return body.substr(b, p - b);
}

// 取 <input ... name="verify" ... value="xxx"> 里的 value
static std::string FindInputValue(const std::string& html, const char* name) {
  std::string key = std::string("name=\"") + name + "\"";
  size_t p = html.find(key);
  if (p == std::string::npos) {
    key = std::string("name=") + name;
    p = html.find(key);
    if (p == std::string::npos) return "";
  }
  size_t lt = html.rfind('<', p);
  size_t gt = html.find('>', p);
  if (lt == std::string::npos || gt == std::string::npos || lt > gt) return "";
  std::string tag = html.substr(lt, gt - lt);
  size_t v = tag.find("value=");
  if (v == std::string::npos) return "";
  v += 6;
  if (v >= tag.size()) return "";
  char quote = tag[v];
  if (quote == '"' || quote == '\'') {
    ++v;
    size_t e = tag.find(quote, v);
    if (e == std::string::npos) return "";
    return tag.substr(v, e - v);
  }
  size_t e = v;
  while (e < tag.size() && tag[e] != ' ' && tag[e] != '\r' && tag[e] != '\n') ++e;
  return tag.substr(v, e - v);
}

static std::string UrlEncode(const std::string& s) {
  std::string out;
  char buf[8];
  for (size_t i = 0; i < s.size(); ++i) {
    unsigned char c = (unsigned char)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else {
      snprintf(buf, sizeof(buf), "%%%02X", c);
      out += buf;
    }
  }
  return out;
}

static AttemptResult RunLuoguAttempt() {
  AttemptResult res;

  std::string cookie = LoadLuoguCookie();
  if (cookie.find("__client_id") == std::string::npos || cookie.find("_uid") == std::string::npos) {
    res.summary = L"还没填洛谷 Cookie";
    res.detail = L"点「洛谷打卡」按提示粘贴一次即可";
    LogLine(L"[洛谷] 没有可用的 Cookie");
    return res;
  }

  std::wstring base = L"User-Agent: " + Utf8ToWide(std::string(kLgUserAgent)) + L"\r\n";
  base += L"Accept: text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8\r\n";
  base += L"Accept-Language: zh-CN,zh;q=0.9\r\n";

  HttpResult home = HttpGet(kLgHost, L"/", base + L"Cookie: " + Utf8ToWide(cookie) + L"\r\n");

  // 首页的 JS 挑战：用页面里新发的 C3VK 换掉旧的（旧的很容易过期），再请求一次
  for (int i = 0; i < 2 && home.ok && home.body.find("name=\"punch\"") == std::string::npos; ++i) {
    std::string tok = FindC3VK(home.body);
    if (tok.empty()) break;
    if (CookieValue(cookie, "C3VK") == tok) break;   // 换了还是一样就别循环了
    cookie = SetCookieValue(cookie, "C3VK", tok);
    home = HttpGet(kLgHost, L"/", base + L"Cookie: " + Utf8ToWide(cookie) + L"\r\n");
  }

  if (!home.ok) {
    res.summary = L"打开洛谷首页失败";
    res.detail = home.error;
    LogLine(L"[洛谷] 失败：" + res.detail);
    return res;
  }
  if (home.status != 200) {
    res.summary = L"打开洛谷首页失败：HTTP " + std::to_wstring(home.status);
    LogLine(L"[洛谷] " + res.summary);
    return res;
  }

  bool hasPunch = home.body.find("name=\"punch\"") != std::string::npos;
  std::string uid = CookieValue(cookie, "_uid");
  bool loggedIn = !uid.empty() && home.body.find("/user/" + uid) != std::string::npos;

  // 打过卡后首页卡片会变成「你已经在洛谷连续打卡了 N 天」
  std::wstring days;
  size_t dp = home.body.find("连续打卡了");
  if (dp != std::string::npos) {
    size_t a = home.body.find('>', dp);
    size_t b = (a == std::string::npos) ? std::string::npos : home.body.find('<', a);
    if (a != std::string::npos && b != std::string::npos && b > a)
      days = Utf8ToWide(home.body.substr(a + 1, b - a - 1));
  }

  LogLine(L"[洛谷] 首页 " + std::to_wstring(home.body.size()) + L" 字节，punch=" +
          (hasPunch ? L"有" : L"无") + L"，登录态=" + (loggedIn ? L"有效" : L"可疑") +
          L"，已打卡=" + (days.empty() ? L"否" : L"是(" + days + L"天)"));

  if (!hasPunch) {
    if (loggedIn) {
      res.ok = true;
      res.summary = L"今天已经打卡过了";
      if (!days.empty()) res.detail = L"洛谷连续打卡 " + days + L" 天";
      LogLine(L"[洛谷] " + res.summary + (days.empty() ? L"" : L"，连续 " + days + L" 天"));
      return res;
    }
    res.summary = L"Cookie 过期了，请重填";
    res.detail = L"首页没有打卡按钮，也没看到登录信息";
    LogLine(L"[洛谷] " + res.summary);
    return res;
  }

  std::string verify = FindInputValue(home.body, "verify");
  std::string form = "verify=" + UrlEncode(verify);

  std::wstring ph = base;
  ph += L"Cookie: " + Utf8ToWide(cookie) + L"\r\n";
  ph += L"Content-Type: application/x-www-form-urlencoded; charset=UTF-8\r\n";
  ph += L"Referer: https://www.luogu.com.cn/\r\n";
  ph += L"Origin: https://www.luogu.com.cn\r\n";
  ph += L"X-Requested-With: XMLHttpRequest\r\n";
  std::string c3vk = CookieValue(cookie, "C3VK");
  if (!c3vk.empty()) ph += L"X-CSRF-Token: " + Utf8ToWide(c3vk) + L"\r\n";

  HttpResult p = HttpPost(kLgHost, kLgPunchPath, ph, form);
  LogLine(L"[洛谷] ajax_punch 原始响应：" + Utf8ToWide(p.body.substr(0, 400)));

  if (!p.ok) {
    res.summary = L"打卡请求失败";
    res.detail = p.error;
    LogLine(L"[洛谷] 失败：" + res.detail);
    return res;
  }

  long code = -1;
  std::string msg;
  JsonLong(p.body, "code", code);
  JsonString(p.body, "message", msg);
  std::wstring wmsg = Utf8ToWide(msg);

  if (code == 200) {
    res.ok = true;
    res.summary = L"打卡成功";
    LogLine(L"[洛谷] " + res.summary);
    return res;
  }
  if (wmsg.find(L"已经") != std::wstring::npos || wmsg.find(L"重复") != std::wstring::npos) {
    res.ok = true;
    res.summary = L"今天已经打卡过了";
    LogLine(L"[洛谷] " + res.summary);
    return res;
  }

  res.summary = L"打卡失败" + (wmsg.empty() ? L"" : L"：" + wmsg);
  res.detail = Utf8ToWide(p.body.substr(0, 200));
  LogLine(L"[洛谷] " + res.summary);
  return res;
}

// ---------------------------------------------------------------- 后台线程

static volatile LONG g_traeBusy = 0;
static volatile LONG g_wbBusy = 0;
static volatile LONG g_lgBusy = 0;

// 被限流后的重试计划（GetTickCount64 基准，0 表示没有待重试）
static ULONGLONG g_traeRetryAt = 0;
static ULONGLONG g_wbRetryAt = 0;

// 限流退避：随机 40~80 分钟
static ULONGLONG RandomRetryDelay() {
  static bool seeded = false;
  if (!seeded) { srand((unsigned)GetTickCount()); seeded = true; }
  return (ULONGLONG)(40 + rand() % 41) * 60000ULL;
}

// 「限流 40:00 后重试」（状态栏窄，只放得下这么长）
static std::wstring RetryText(ULONGLONG ms) {
  wchar_t buf[32];
  swprintf(buf, 32, L"限流 %d:%02d 后重试", (int)(ms / 60000ULL), (int)((ms / 1000ULL) % 60ULL));
  return buf;
}

// 结果落到对应的那一行
static void ApplyTrae(const AttemptResult& r) {
  std::lock_guard<std::mutex> lock(g_mtx);
  g_statusText = r.summary;
  if (r.credits > 0) g_creditText = L"今日积分：" + std::to_wstring(r.credits);
  else if (r.ok)     g_creditText = L"今日积分：已领取";
  else               g_creditText = L"今日积分：未获取";
  g_statusColor = r.ok ? RGB(30, 142, 62) : RGB(192, 57, 43);
  g_detailText = r.detail.empty() ? L"" : L"Trae：" + r.detail;

  if (r.rateLimited) {
    ULONGLONG delay = RandomRetryDelay();
    g_traeRetryAt = GetTickCount64() + delay;
    g_statusText = RetryText(delay);
    LogLine(L"[Trae] 被限流，将在 " + std::to_wstring(delay / 60000ULL) + L" 分钟后重试");
  } else {
    g_traeRetryAt = 0;
  }
}

static void ApplyWb(const AttemptResult& w) {
  std::lock_guard<std::mutex> lock(g_mtx);
  g_wbStatusText = w.summary;
  if (w.credits > 0) g_wbCreditText = L"今日积分：" + std::to_wstring(w.credits);
  else if (w.ok)     g_wbCreditText = L"今日积分：已领取";
  else               g_wbCreditText = L"今日积分：未获取";
  g_wbColor = w.ok ? RGB(30, 142, 62) : RGB(192, 57, 43);

  if (w.rateLimited) {
    ULONGLONG delay = RandomRetryDelay();
    g_wbRetryAt = GetTickCount64() + delay;
    g_wbStatusText = RetryText(delay);
    LogLine(L"[WorkBuddy] 被限流，将在 " + std::to_wstring(delay / 60000ULL) + L" 分钟后重试");
  } else {
    g_wbRetryAt = 0;
  }
}

static void ApplyBuddy(const AttemptResult& b) {
  std::lock_guard<std::mutex> lock(g_mtx);
  g_buddyStatusText = b.summary;
  g_buddyCreditText = b.detail.empty() ? L"伙伴：未获取" : L"伙伴：" + b.detail;
  g_buddyColor = b.ok ? RGB(30, 142, 62) : RGB(192, 57, 43);
  SYSTEMTIME st;
  GetLocalTime(&st);
  g_buddyDayKey = st.wYear * 10000 + st.wMonth * 100 + st.wDay;
  g_buddyTraveling = b.traveling;
  g_buddyLimit = b.limitReached;
}

static DWORD WINAPI TraeProc(LPVOID) {
  ApplyTrae(RunAttempt(DetectDeviceId(), DetectAppVersion()));
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  InterlockedExchange(&g_traeBusy, 0);
  return 0;
}

static DWORD WINAPI WbProc(LPVOID) {
  ApplyWb(RunWorkBuddyAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  InterlockedExchange(&g_wbBusy, 0);
  return 0;
}

static void ApplyLuogu(const AttemptResult& r) {
  std::lock_guard<std::mutex> lock(g_mtx);
  g_lgStatusText = r.summary;
  if (r.ok)            g_lgCreditText = L"洛谷：今日已打卡";
  else if (!HasLuoguCookie()) g_lgCreditText = L"Cookie：未填写";
  else                 g_lgCreditText = L"Cookie：已保存，但这次没打上";
  g_lgColor = r.ok ? RGB(30, 142, 62) : RGB(192, 57, 43);
}

static DWORD WINAPI LgProc(LPVOID) {
  ApplyLuogu(RunLuoguAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  InterlockedExchange(&g_lgBusy, 0);
  return 0;
}

// 到点自动跑：四个依次跑一遍
static DWORD WINAPI AllProc(LPVOID) {
  std::wstring deviceId = DetectDeviceId();
  std::wstring appVersion = DetectAppVersion();

  ApplyTrae(RunAttempt(deviceId, appVersion));
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  ApplyWb(RunWorkBuddyAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  ApplyLuogu(RunLuoguAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  ApplyBuddy(RunBuddyTravelAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);

  InterlockedExchange(&g_traeBusy, 0);
  InterlockedExchange(&g_wbBusy, 0);
  InterlockedExchange(&g_lgBusy, 0);
  InterlockedExchange(&g_buddyBusy, 0);
  return 0;
}

static bool StartThread(LPTHREAD_START_ROUTINE proc, volatile LONG* flag) {
  if (InterlockedCompareExchange(flag, 1, 0) != 0) return false;
  HANDLE t = CreateThread(NULL, 0, proc, NULL, 0, NULL);
  if (t) { CloseHandle(t); return true; }
  InterlockedExchange(flag, 0);
  return false;
}

static void StartTrae() {
  if (!StartThread(TraeProc, &g_traeBusy)) return;
  if (g_hStatus) SetWindowTextW(g_hStatus, L"正在签到…");
}

static void StartWb() {
  if (!StartThread(WbProc, &g_wbBusy)) return;
  if (g_hWbStatus) SetWindowTextW(g_hWbStatus, L"正在签到…");
}

static bool EnsureLuoguCookie();   // 见 UI 段

static void StartLuogu() {
  if (!EnsureLuoguCookie()) return;
  if (!StartThread(LgProc, &g_lgBusy)) return;
  if (g_hLgStatus) SetWindowTextW(g_hLgStatus, L"正在打卡…");
}

static void StartAttempt() {
  if (InterlockedCompareExchange(&g_traeBusy, 1, 1) != 0) return;
  if (InterlockedCompareExchange(&g_wbBusy, 1, 1) != 0) return;
  if (InterlockedCompareExchange(&g_lgBusy, 1, 1) != 0) return;
  if (InterlockedCompareExchange(&g_buddyBusy, 1, 1) != 0) return;

  if (g_hStatus) SetWindowTextW(g_hStatus, L"正在签到…");
  if (g_hWbStatus) SetWindowTextW(g_hWbStatus, L"正在签到…");
  if (g_hLgStatus) SetWindowTextW(g_hLgStatus, L"正在打卡…");
  if (g_hBuddyStatus) SetWindowTextW(g_hBuddyStatus, L"正在查旅行状态…");

  if (StartThread(AllProc, &g_traeBusy)) {
    InterlockedExchange(&g_wbBusy, 1);
    InterlockedExchange(&g_lgBusy, 1);
    InterlockedExchange(&g_buddyBusy, 1);
  }
}

// 只刷新 Buddy 旅行这一行（10 分钟轮询用，不必重跑签到）
static DWORD WINAPI BuddyProc(LPVOID) {
  ApplyBuddy(RunBuddyTravelAttempt());
  PostMessage(g_hwnd, WM_APP_REFRESH, 0, 0);
  InterlockedExchange(&g_buddyBusy, 0);
  return 0;
}

static void StartBuddy() {
  if (!StartThread(BuddyProc, &g_buddyBusy)) return;
  if (g_hBuddyStatus) {
    SetWindowTextW(g_hBuddyStatus, g_buddyTraveling ? L"正在领取旅行奖励…" : L"正在查旅行状态…");
  }
}

// ---------------------------------------------------------------- 自动调度

static std::wstring NextScheduleText() {
  SYSTEMTIME st;
  GetLocalTime(&st);

  for (int i = 0; i < kSlotCount; ++i) {
    if (st.wHour < g_slots[i]) {
      wchar_t buf[64];
      swprintf(buf, 64, L"下次自动尝试：今天 %02d:00", g_slots[i]);
      return buf;
    }
  }
  wchar_t buf[64];
  swprintf(buf, 64, L"下次自动尝试：明天 %02d:00", g_slots[0]);
  return buf;
}

static void RefreshUI();

static void TickSchedule() {
  SYSTEMTIME st;
  GetLocalTime(&st);
  int dayKey = st.wYear * 10000 + st.wMonth * 100 + st.wDay;

  // 跨天：昨天的旅行状态作废，按钮回到「派伙伴去旅行」可点状态
  if (g_buddyDayKey != dayKey) {
    g_buddyDayKey = dayKey;
    g_buddyTraveling = false;
    g_buddyLimit = false;
    g_buddyStatusText = L"等待首次尝试…";
    RefreshUI();
  }

  bool start = false;
  for (int i = 0; i < kSlotCount; ++i) {
    bool passed = (st.wHour > g_slots[i]) || (st.wHour == g_slots[i]);
    if (!passed || g_doneDayKey[i] == dayKey) continue;
    g_doneDayKey[i] = dayKey;   // 同一个时间点当天只尝试一次
    start = true;               // 若启动时已过多个时间点，只补跑一次
  }
  if (start) StartAttempt();

  // 伙伴在路上时，每 10 分钟刷一次旅行状态（回来就顺手领奖励）
  ULONGLONG pollAt = g_travelNextPollAt;
  if (pollAt != 0 && GetTickCount64() >= pollAt) {
    g_travelNextPollAt = 0;
    StartBuddy();
  }

  // 积分监控：Trae 与 WorkBuddy 各自独立计时、各自独立随机抖动
  // 首次（两个时间点都还是 0）先两边合查一次，建立各自的下次时间，避免两条线抢跑
  if (g_nextTraeTick == 0 && g_nextWbTick == 0) {
    StartThread(SampleProc, &g_sampleBusy);
  } else {
    ULONGLONG tickNow = GetTickCount64();
    if (tickNow >= g_nextTraeTick) StartTraeQuery();
    if (tickNow >= g_nextWbTick) StartWbQuery();
  }

  // 被限流的模块：先显示倒计时，到点自己再打一次（还失败就再排一次）
  ULONGLONG now = GetTickCount64();
  bool traeDue = false, wbDue = false;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    if (g_traeRetryAt != 0) {
      if (now >= g_traeRetryAt) {
        traeDue = true;
      } else if (InterlockedCompareExchange(&g_traeBusy, 1, 1) == 0) {
        g_statusText = RetryText(g_traeRetryAt - now);
        if (g_hStatus) SetWindowTextW(g_hStatus, g_statusText.c_str());
      }
    }
    if (g_wbRetryAt != 0) {
      if (now >= g_wbRetryAt) {
        wbDue = true;
      } else if (InterlockedCompareExchange(&g_wbBusy, 1, 1) == 0) {
        g_wbStatusText = RetryText(g_wbRetryAt - now);
        if (g_hWbStatus) SetWindowTextW(g_hWbStatus, g_wbStatusText.c_str());
      }
    }
  }
  if (traeDue && StartThread(TraeProc, &g_traeBusy)) {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_traeRetryAt = 0;
    g_statusText = L"正在重试签到…";
    if (g_hStatus) SetWindowTextW(g_hStatus, g_statusText.c_str());
  }
  if (wbDue && StartThread(WbProc, &g_wbBusy)) {
    std::lock_guard<std::mutex> lock(g_mtx);
    g_wbRetryAt = 0;
    g_wbStatusText = L"正在重试签到…";
    if (g_hWbStatus) SetWindowTextW(g_hWbStatus, g_wbStatusText.c_str());
  }

  if (g_hNext) SetWindowTextW(g_hNext, NextScheduleText().c_str());
}

// ---------------------------------------------------------------- UI

// Buddy 按钮按旅行状态切换：在路上 -> 领取奖励；今日已派过 -> 禁用；否则 -> 派出去
static void ApplyBuddyButton(bool traveling, bool limit) {
  if (!g_hBtnBuddy) return;
  if (traveling) {
    SetWindowTextW(g_hBtnBuddy, L"领取旅行奖励");
    EnableWindow(g_hBtnBuddy, TRUE);
  } else if (limit) {
    SetWindowTextW(g_hBtnBuddy, L"今日已派过");
    EnableWindow(g_hBtnBuddy, FALSE);
  } else {
    SetWindowTextW(g_hBtnBuddy, L"派伙伴去旅行");
    EnableWindow(g_hBtnBuddy, TRUE);
  }
}

static void RefreshUI() {
  std::wstring s, c, ws, wc, bs, bc, ls, lc, d, ep, us;
  bool traveling, limit;
  {
    std::lock_guard<std::mutex> lock(g_mtx);
    s = g_statusText;
    c = g_creditText;
    ws = g_wbStatusText;
    wc = g_wbCreditText;
    bs = g_buddyStatusText;
    bc = g_buddyCreditText;
    ls = g_lgStatusText;
    lc = g_lgCreditText;
    d = g_detailText;
    ep = g_expireText;
    us = g_usageText;
    traveling = g_buddyTraveling;
    limit = g_buddyLimit;
  }
  if (g_hStatus) SetWindowTextW(g_hStatus, s.c_str());
  if (g_hCredit) SetWindowTextW(g_hCredit, c.c_str());
  if (g_hWbStatus) SetWindowTextW(g_hWbStatus, ws.c_str());
  if (g_hWbCredit) SetWindowTextW(g_hWbCredit, wc.c_str());
  if (g_hLgStatus) SetWindowTextW(g_hLgStatus, ls.c_str());
  if (g_hLgCredit) SetWindowTextW(g_hLgCredit, lc.c_str());
  if (g_hBuddyStatus) SetWindowTextW(g_hBuddyStatus, bs.c_str());
  if (g_hBuddyCredit) SetWindowTextW(g_hBuddyCredit, bc.c_str());
  if (g_hDetail) SetWindowTextW(g_hDetail, d.c_str());
  if (g_hExpire) SetWindowTextW(g_hExpire, ep.c_str());
  if (g_hUsage) SetWindowTextW(g_hUsage, us.c_str());
  if (g_hExpire) InvalidateRect(g_hExpire, NULL, TRUE);
  ApplyBuddyButton(traveling, limit);
  if (g_hStatus) InvalidateRect(g_hStatus, NULL, TRUE);
  if (g_hWbStatus) InvalidateRect(g_hWbStatus, NULL, TRUE);
  if (g_hLgStatus) InvalidateRect(g_hLgStatus, NULL, TRUE);
  if (g_hBuddyStatus) InvalidateRect(g_hBuddyStatus, NULL, TRUE);
}

static HWND MakeText(HWND parent, const wchar_t* text, int x, int y, int w, int h, HFONT font) {
  HWND hw = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE,
                            S(x), S(y), S(w), S(h), parent, NULL, NULL, NULL);
  SendMessageW(hw, WM_SETFONT, (WPARAM)font, TRUE);
  return hw;
}

static void OpenLogFolder() {
  std::wstring dir = ExeDir() + L"\\logs";
  CreateDirectoryW(dir.c_str(), NULL);
  ShellExecuteW(NULL, L"open", dir.c_str(), NULL, NULL, SW_SHOWNORMAL);
}

// ---------------------------------------------------------------- 洛谷 Cookie 输入框

static HWND g_dlgEdit = NULL;
static bool g_dlgOk = false;
static std::wstring g_dlgText;

static LRESULT CALLBACK CookieDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CTLCOLORSTATIC: {
      HDC hdc = (HDC)wParam;
      SetBkColor(hdc, RGB(255, 255, 255));
      SetTextColor(hdc, RGB(70, 70, 70));
      return (LRESULT)g_bgBrush;
    }
    case WM_COMMAND: {
      switch (LOWORD(wParam)) {
        case ID_DLG_SAVE: {
          wchar_t buf[4096] = {};
          GetWindowTextW(g_dlgEdit, buf, 4096);
          g_dlgText = buf;
          g_dlgOk = true;
          DestroyWindow(hwnd);
          return 0;
        }
        case ID_DLG_CANCEL:
          DestroyWindow(hwnd);
          return 0;
        case ID_DLG_OPEN:
          ShellExecuteW(NULL, L"open", L"https://www.luogu.com.cn/", NULL, NULL, SW_SHOWNORMAL);
          return 0;
      }
      return 0;
    }
    case WM_CLOSE:
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// 返回 true 表示现在有可用 Cookie
static bool PromptLuoguCookie() {
  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = CookieDlgProc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  wc.lpszClassName = L"AutoSignInCookieDlg";
  RegisterClassExW(&wc);

  const int w = S(496), h = S(352);
  RECT pr = {};
  if (g_hwnd) GetWindowRect(g_hwnd, &pr);
  int x = pr.left + 40, y = pr.top + 40;

  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, L"AutoSignInCookieDlg", L"填入洛谷 Cookie",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
                             x, y, w, h, g_hwnd, NULL, GetModuleHandleW(NULL), NULL);
  if (!dlg) return false;

  const wchar_t* tip =
    L"1. 在已登录洛谷的 Chrome 里按 F12\n"
    L"2. Application（应用）→ 存储 → Cookie\n"
    L"3. 选 www.luogu.com.cn，抄下这两行：\n"
    L"     __client_id=...\n"
    L"     _uid=...\n"
    L"4. 粘到下面（整段 cURL 也行），点保存\n"
    L"     形如 __client_id=...; _uid=...";
  HWND tipWnd = MakeText(dlg, tip, 16, 10, 452, 142, g_fontBody);
  (void)tipWnd;

  std::string cur = LoadLuoguCookie();
  g_dlgEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", Utf8ToWide(cur).c_str(),
                              WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
                                ES_MULTILINE | ES_AUTOVSCROLL | ES_LEFT,
                              S(16), S(158), S(452), S(96), dlg, (HMENU)ID_DLG_EDIT, NULL, NULL);
  SendMessageW(g_dlgEdit, WM_SETFONT, (WPARAM)g_fontBody, TRUE);

  HWND open = CreateWindowExW(0, L"BUTTON", L"打开洛谷", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                              S(16), S(268), S(96), S(32), dlg, (HMENU)ID_DLG_OPEN, NULL, NULL);
  HWND save = CreateWindowExW(0, L"BUTTON", L"保存并打卡", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                              S(244), S(268), S(116), S(32), dlg, (HMENU)ID_DLG_SAVE, NULL, NULL);
  HWND cancel = CreateWindowExW(0, L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE | WS_TABSTOP,
                                S(372), S(268), S(96), S(32), dlg, (HMENU)ID_DLG_CANCEL, NULL, NULL);
  SendMessageW(open, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
  SendMessageW(save, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
  SendMessageW(cancel, WM_SETFONT, (WPARAM)g_fontBody, TRUE);

  g_dlgOk = false;
  g_dlgText.clear();
  if (g_hwnd) EnableWindow(g_hwnd, FALSE);
  ShowWindow(dlg, SW_SHOW);
  UpdateWindow(dlg);

  MSG msg;
  while (IsWindow(dlg) && GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (!IsDialogMessageW(dlg, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }
  if (g_hwnd) {
    EnableWindow(g_hwnd, TRUE);
    SetForegroundWindow(g_hwnd);
  }

  if (!g_dlgOk) return false;

  std::string cookie = ExtractCookieFromInput(WideToUtf8(g_dlgText));
  if (cookie.find("__client_id") == std::string::npos || cookie.find("_uid") == std::string::npos) {
    MessageBoxW(g_hwnd,
                L"这段里面没找到 __client_id 和 _uid。\n"
                L"请按上面的步骤，从 Application → Cookies 里把这两行的「名称=值」都复制过来。",
                L"Cookie 不完整", MB_ICONWARNING | MB_OK);
    return false;
  }
  SaveLuoguCookie(cookie);
  LogLine(L"[洛谷] 已保存 Cookie");
  return true;
}

static bool EnsureLuoguCookie() {
  if (HasLuoguCookie()) return true;
  return PromptLuoguCookie();
}

static void UpdateScheduleUI() {
  wchar_t a[8], b[8], note[192];
  swprintf(a, 8, L"%02d", g_slots[0]);
  swprintf(b, 8, L"%02d", g_slots[1]);
  if (g_hEdit1) SetWindowTextW(g_hEdit1, a);
  if (g_hEdit2) SetWindowTextW(g_hEdit2, b);
  swprintf(note, 192, L"每天 %02d:00、%02d:00 各自动尝试 1 次；Trae、WorkBuddy 需保持登录。",
           g_slots[0], g_slots[1]);
  if (g_hNote) SetWindowTextW(g_hNote, note);
  if (g_hNext) SetWindowTextW(g_hNext, NextScheduleText().c_str());
}

static bool ReadHourEdit(HWND hEdit, int& hour) {
  wchar_t buf[8] = {};
  GetWindowTextW(hEdit, buf, 8);
  std::wstring s(buf);
  size_t a = s.find_first_not_of(L" \t\r\n");
  size_t b = s.find_last_not_of(L" \t\r\n");
  if (a == std::wstring::npos) return false;
  s = s.substr(a, b - a + 1);
  if (s.size() > 2) return false;
  for (wchar_t c : s) {
    if (c < L'0' || c > L'9') return false;
  }
  int v = (int)wcstol(s.c_str(), NULL, 10);
  if (v < 0 || v > 23) return false;
  hour = v;
  return true;
}

static void OnSaveSchedule() {
  int h1 = g_slots[0], h2 = g_slots[1];
  if (!ReadHourEdit(g_hEdit1, h1) || !ReadHourEdit(g_hEdit2, h2)) {
    MessageBoxW(g_hwnd, L"时间请填 0-23 之间的整数，例如 20 和 22。", L"时间格式不对",
                MB_ICONWARNING | MB_OK);
    return;
  }

  g_slots[0] = h1;
  g_slots[1] = h2;
  SaveSchedule();
  for (int i = 0; i < kSlotCount; ++i) g_doneDayKey[i] = 0;  // 换了时间，当天重新判定
  UpdateScheduleUI();

  wchar_t msg[128];
  swprintf(msg, 128, L"已保存：每天 %02d:00 和 %02d:00 自动尝试。", h1, h2);
  MessageBoxW(g_hwnd, msg, L"签到时间", MB_ICONINFORMATION | MB_OK);
}

// ---------------------------------------------------------------- 托盘

static void ShowMainWindow() {
  if (!g_hwnd) return;
  ShowWindow(g_hwnd, SW_SHOW);
  SetForegroundWindow(g_hwnd);
}

// 从 exe 资源里按指定尺寸取图标；资源缺失时退回系统默认图标
static HICON LoadAppIcon(int cx) {
  HICON h = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP),
                              IMAGE_ICON, cx, cx, LR_SHARED);
  return h ? h : LoadIconW(NULL, IDI_APPLICATION);
}

static HICON AppIcon() {
  static HICON icon = NULL;
  if (!icon) icon = LoadAppIcon(GetSystemMetrics(SM_CXICON));
  return icon;
}

// 托盘 / 标题栏小图标用 16px 的原始尺寸，免得被拉伸糊掉
static HICON AppIconSmall() {
  static HICON icon = NULL;
  if (!icon) icon = LoadAppIcon(GetSystemMetrics(SM_CXSMICON));
  return icon;
}

static void TrayInit(HWND hwnd) {
  ZeroMemory(&g_nid, sizeof(g_nid));
  g_nid.cbSize = sizeof(NOTIFYICONDATAW);
  g_nid.hWnd = hwnd;
  g_nid.uID = 1;
  g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  g_nid.uCallbackMessage = WM_TRAY;
  g_nid.hIcon = AppIconSmall();
  lstrcpyW(g_nid.szTip, L"AutoSignIn · Trae / WorkBuddy / 洛谷 每日签到");
  Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void TrayRemove() {
  if (g_nid.hWnd) {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    g_nid.hWnd = NULL;
  }
}

static void ShowTrayMenu() {
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  AppendMenuW(menu, MF_STRING, ID_TRAY_SHOW, L"显示窗口");
  AppendMenuW(menu, MF_STRING, ID_TRAY_RUN, L"立即签到");
  AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
  AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"退出");

  SetForegroundWindow(g_hwnd);
  POINT pt;
  GetCursorPos(&pt);
  TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN, pt.x, pt.y, 0, g_hwnd, NULL);
  DestroyMenu(menu);
  PostMessageW(g_hwnd, WM_NULL, 0, 0);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_CREATE: {
      g_bgBrush = CreateSolidBrush(RGB(255, 255, 255));

      g_fontTitle  = CreateFontW(FS(-24), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
      g_fontStatus = CreateFontW(FS(-18), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
      g_fontBody   = CreateFontW(FS(-15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
      g_fontLabel  = CreateFontW(FS(-16), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");

      MakeText(hwnd, L"Trae / WorkBuddy / 洛谷 每日签到", 24, 16, 660, 34, g_fontTitle);

      // 积分监控两行：哪边积分先过期 + 双方余额概览
      g_hExpire = MakeText(hwnd, g_expireText.c_str(), 24, 52, 660, 26, g_fontStatus);
      // 让「最快过期」这行 STATIC 可以接收点击（STN_CLICKED），点开明细弹窗
      SetWindowLongPtrW(g_hExpire, GWL_STYLE, GetWindowLongPtrW(g_hExpire, GWL_STYLE) | SS_NOTIFY);
      g_hUsage = MakeText(hwnd, g_usageText.c_str(), 24, 80, 660, 24, g_fontBody);

      // Trae 一行
      MakeText(hwnd, L"Trae", 24, 112, 100, 24, g_fontLabel);
      g_hStatus = MakeText(hwnd, g_statusText.c_str(), 148, 112, 392, 26, g_fontStatus);
      g_hCredit = MakeText(hwnd, L"今日积分：未获取", 148, 140, 392, 24, g_fontBody);

      // WorkBuddy 一行
      MakeText(hwnd, L"WorkBuddy", 24, 168, 100, 24, g_fontLabel);
      g_hWbStatus = MakeText(hwnd, g_wbStatusText.c_str(), 148, 168, 392, 26, g_fontStatus);
      g_hWbCredit = MakeText(hwnd, L"今日积分：未获取", 148, 196, 392, 24, g_fontBody);

      // 洛谷一行
      MakeText(hwnd, L"洛谷", 24, 230, 100, 24, g_fontLabel);
      g_hLgStatus = MakeText(hwnd, L"等待首次尝试…", 148, 230, 392, 26, g_fontStatus);
      g_hLgCredit = MakeText(hwnd, L"Cookie：未填写", 148, 258, 392, 24, g_fontBody);

      // Buddy 旅行一行
      MakeText(hwnd, L"Buddy 旅行", 24, 292, 100, 24, g_fontLabel);
      g_hBuddyStatus = MakeText(hwnd, L"等待首次尝试…", 148, 292, 392, 26, g_fontStatus);
      g_hBuddyCredit = MakeText(hwnd, L"伙伴：未获取", 148, 320, 392, 24, g_fontBody);

      g_hDetail = MakeText(hwnd, L"", 24, 352, 660, 22, g_fontBody);
      g_hNext   = MakeText(hwnd, L"", 24, 376, 660, 22, g_fontBody);

      // 自动时间设置行
      wchar_t e1[8], e2[8];
      swprintf(e1, 8, L"%02d", g_slots[0]);
      swprintf(e2, 8, L"%02d", g_slots[1]);
      MakeText(hwnd, L"自动时间：", 24, 412, 76, 24, g_fontBody);
      g_hEdit1 = CreateWindowExW(0, L"EDIT", e1,
                                 WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER | ES_CENTER,
                                 S(104), S(408), S(46), S(26), hwnd, (HMENU)ID_EDIT1, NULL, NULL);
      MakeText(hwnd, L":00", 154, 412, 32, 24, g_fontBody);
      MakeText(hwnd, L"和", 188, 412, 22, 24, g_fontBody);
      g_hEdit2 = CreateWindowExW(0, L"EDIT", e2,
                                 WS_CHILD | WS_VISIBLE | WS_BORDER | ES_NUMBER | ES_CENTER,
                                 S(212), S(408), S(46), S(26), hwnd, (HMENU)ID_EDIT2, NULL, NULL);
      MakeText(hwnd, L":00", 262, 412, 32, 24, g_fontBody);
      g_hSave = CreateWindowExW(0, L"BUTTON", L"保存时间", WS_CHILD | WS_VISIBLE,
                                S(306), S(404), S(96), S(32), hwnd, (HMENU)ID_SAVE, NULL, NULL);
      g_hBtnLog = CreateWindowExW(0, L"BUTTON", L"打开日志", WS_CHILD | WS_VISIBLE,
                                  S(414), S(404), S(96), S(32), hwnd, (HMENU)ID_LOG, NULL, NULL);
      SendMessageW(g_hEdit1, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hEdit2, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hSave, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hBtnLog, WM_SETFONT, (WPARAM)g_fontBody, TRUE);

      g_hBtnTrae = CreateWindowExW(0, L"BUTTON", L"签到 Trae", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                                   S(24), S(452), S(112), S(36), hwnd, (HMENU)ID_RUN, NULL, NULL);
      g_hBtnWb = CreateWindowExW(0, L"BUTTON", L"签到 WorkBuddy", WS_CHILD | WS_VISIBLE,
                                 S(144), S(452), S(128), S(36), hwnd, (HMENU)ID_RUN_WB, NULL, NULL);
      g_hBtnLg = CreateWindowExW(0, L"BUTTON", L"洛谷打卡", WS_CHILD | WS_VISIBLE,
                                 S(280), S(452), S(104), S(36), hwnd, (HMENU)ID_RUN_LG, NULL, NULL);
      g_hBtnBuddy = CreateWindowExW(0, L"BUTTON", L"派伙伴去旅行", WS_CHILD | WS_VISIBLE,
                                    S(392), S(452), S(136), S(36), hwnd, (HMENU)ID_RUN_BUDDY, NULL, NULL);
      SendMessageW(g_hBtnTrae, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hBtnWb, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hBtnLg, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      SendMessageW(g_hBtnBuddy, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      ApplyBuddyButton(false, false);

      g_hBtnChart = CreateWindowExW(0, L"BUTTON", L"积分走势图", WS_CHILD | WS_VISIBLE,
                                    S(24), S(500), S(112), S(36), hwnd, (HMENU)ID_CHART, NULL, NULL);
      SendMessageW(g_hBtnChart, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      g_hBtnQuery = CreateWindowExW(0, L"BUTTON", L"查询余额", WS_CHILD | WS_VISIBLE,
                                    S(144), S(500), S(112), S(36), hwnd, (HMENU)ID_QUERY, NULL, NULL);
      SendMessageW(g_hBtnQuery, WM_SETFONT, (WPARAM)g_fontBody, TRUE);
      g_hNote = MakeText(hwnd, L"", 24, 548, 620, 22, g_fontBody);
      MakeText(hwnd, L"积分每 15 分钟自动采样一次（随机延迟 0~7 分钟）；关闭窗口会缩到托盘。",
               24, 572, 620, 22, g_fontBody);

      UpdateScheduleUI();
      TrayInit(hwnd);

      LoadCsv();          // 历史积分记录加载进内存，供走势图使用
      SetTimer(hwnd, 1, 1000, NULL);
      TickSchedule();     // 两个计时点都是 0，首个 tick 会各查一次 Trae / WorkBuddy
      return 0;
    }

    case WM_TIMER:
      if (wParam == 1) TickSchedule();
      return 0;

    case WM_COMMAND:
      // 「最快过期」行被点击 -> 打开明细弹窗
      if (HIWORD(wParam) == STN_CLICKED && (HWND)lParam == g_hExpire) {
        OpenExpireDetail();
        return 0;
      }
      switch (LOWORD(wParam)) {
        case ID_RUN:       StartTrae(); break;
        case ID_RUN_WB:    StartWb(); break;
        case ID_RUN_LG:    StartLuogu(); break;
        case ID_RUN_BUDDY: StartBuddy(); break;
        case ID_LOG:       OpenLogFolder(); break;
        case ID_SAVE:      OnSaveSchedule(); break;
        case ID_CHART:     OpenChartWindow(); break;
        case ID_QUERY:     StartManualQuery(); break;
        case ID_TRAY_SHOW: ShowMainWindow(); break;
        case ID_TRAY_RUN:  ShowMainWindow(); StartAttempt(); break;
        case ID_TRAY_EXIT: DestroyWindow(hwnd); break;
      }
      return 0;

    case WM_APP_AUTHWARN: {
      std::wstring text;
      {
        std::lock_guard<std::mutex> lock(g_mtx);
        text = g_authWarnText;
      }
      if (!text.empty())
        MessageBoxW(hwnd, text.c_str(), L"登录提醒", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND | MB_SYSTEMMODAL);
      return 0;
    }

    case WM_TRAY:
      if (lParam == WM_LBUTTONUP || lParam == WM_LBUTTONDBLCLK) ShowMainWindow();
      else if (lParam == WM_RBUTTONUP) ShowTrayMenu();
      return 0;

    case WM_APP_SHOW:
      ShowMainWindow();
      return 0;

    case WM_CTLCOLORSTATIC: {
      HDC hdc = (HDC)wParam;
      HWND child = (HWND)lParam;
      SetBkColor(hdc, RGB(255, 255, 255));
      if (child == g_hExpire)  SetTextColor(hdc, g_expireColor);
      else if (child == g_hStatus)   SetTextColor(hdc, g_statusColor);
      else if (child == g_hWbStatus) SetTextColor(hdc, g_wbColor);
      else if (child == g_hLgStatus) SetTextColor(hdc, g_lgColor);
      else if (child == g_hBuddyStatus) SetTextColor(hdc, g_buddyColor);
      else if (child == g_hNext || child == g_hNote || child == g_hUsage) SetTextColor(hdc, RGB(120, 120, 120));
      else SetTextColor(hdc, RGB(55, 55, 55));
      return (LRESULT)g_bgBrush;
    }

    case WM_APP_REFRESH:
      RefreshUI();
      if (g_hBtnQuery) EnableWindow(g_hBtnQuery, TRUE);
      {
        // 有新的采样入库，走势图若开着就跟着刷新
        HWND ch = FindWindowW(L"AutoSignInChartWnd", NULL);
        if (ch) InvalidateRect(ch, NULL, FALSE);
      }
      return 0;

    case WM_CLOSE:
      // 关闭只缩到托盘，真正退出走托盘菜单
      ShowWindow(hwnd, SW_HIDE);
      return 0;

    case WM_DESTROY:
      TrayRemove();
      KillTimer(hwnd, 1);
      if (g_fontTitle) DeleteObject(g_fontTitle);
      if (g_fontStatus) DeleteObject(g_fontStatus);
      if (g_fontBody) DeleteObject(g_fontBody);
      if (g_fontLabel) DeleteObject(g_fontLabel);
      if (g_bgBrush) DeleteObject(g_bgBrush);
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------- 控制台自检模式

static bool HasArg(const wchar_t* name) {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  bool found = false;
  for (int i = 1; i < argc; ++i) {
    if (_wcsicmp(argv[i], name) == 0) { found = true; break; }
  }
  if (argv) LocalFree(argv);
  return found;
}

static void ConsoleWrite(const std::wstring& text) {
  HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD written = 0;
  if (h && h != INVALID_HANDLE_VALUE) WriteConsoleW(h, text.c_str(), (DWORD)text.size(), &written, NULL);
}

static int RunConsoleMode() {
  if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();

  HANDLE hOut = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            NULL, OPEN_EXISTING, 0, NULL);
  if (hOut != INVALID_HANDLE_VALUE) SetStdHandle(STD_OUTPUT_HANDLE, hOut);

  AttemptResult r = RunAttempt(DetectDeviceId(), DetectAppVersion());
  AttemptResult w = RunWorkBuddyAttempt();
  AttemptResult l = RunLuoguAttempt();
  AttemptResult b = RunBuddyTravelAttempt();

  ConsoleWrite(L"\r\n[Trae] " + r.summary + L"\r\n");
  if (!r.detail.empty()) ConsoleWrite(L"   " + r.detail + L"\r\n");
  ConsoleWrite(L"[WorkBuddy] " + w.summary + L"\r\n");
  if (!w.detail.empty()) ConsoleWrite(L"   " + w.detail + L"\r\n");
  ConsoleWrite(L"[洛谷] " + l.summary + L"\r\n");
  if (!l.detail.empty()) ConsoleWrite(L"   " + l.detail + L"\r\n");
  ConsoleWrite(L"[Buddy] " + b.summary + L"\r\n");
  if (!b.detail.empty()) ConsoleWrite(L"   伙伴：" + b.detail + L"\r\n");
  ConsoleWrite(L"\r\n");
  return (r.ok && w.ok && l.ok && b.ok) ? 0 : 1;
}

// ---------------------------------------------------------------- 入口

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
  if (HasArg(L"--check")) return RunConsoleMode();

  // 声明 DPI 感知：优先 Per-Monitor v2，失败退 System Aware，再退老 API
  {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    typedef BOOL (WINAPI *FnCtx)(HANDLE);
    typedef BOOL (WINAPI *FnOld)(void);
    FnCtx pCtx = (FnCtx)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
    BOOL ok = FALSE;
    if (pCtx) {
      ok = pCtx((HANDLE)-4);                    // PER_MONITOR_AWARE_V2
      if (!ok) ok = pCtx((HANDLE)-2);           // SYSTEM_AWARE
    }
    if (!ok) {
      FnOld pOld = (FnOld)GetProcAddress(u32, "SetProcessDPIAware");
      if (pOld) pOld();
    }
    HDC dc = GetDC(NULL);
    if (dc) {
      g_scale = (double)GetDeviceCaps(dc, LOGPIXELSX) / 96.0;
      if (g_scale < 1.0) g_scale = 1.0;
      ReleaseDC(NULL, dc);
    }
  }

  LoadSchedule();   // 读 config.ini 里的自动签到时间

  // 单实例：已有实例就把它的窗口叫出来
  HANDLE once = CreateMutexW(NULL, TRUE, L"Local\\AutoSignIn.SingleInstance");
  if (once && GetLastError() == ERROR_ALREADY_EXISTS) {
    HWND prev = FindWindowW(L"AutoSignInWnd", NULL);
    if (prev) {
      PostMessageW(prev, WM_APP_SHOW, 0, 0);
    } else {
      MessageBoxW(NULL, L"Trae 每日签到已经在运行了（可能在托盘里）。", L"AutoSignIn",
                  MB_ICONINFORMATION | MB_OK);
    }
    return 0;
  }

  WNDCLASSEXW wc = {};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInstance;
  wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
  wc.hIcon = AppIcon();
  wc.hIconSm = AppIconSmall();
  wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
  wc.lpszClassName = L"AutoSignInWnd";
  RegisterClassExW(&wc);

  int w = S(700), h = S(648);
  int sx = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
  int sy = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

  g_hwnd = CreateWindowExW(0, L"AutoSignInWnd", L"AutoSignIn —— Trae / WorkBuddy / 洛谷 每日签到",
                           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                           sx, sy, w, h, NULL, NULL, hInstance, NULL);
  if (!g_hwnd) return 1;

  ShowWindow(g_hwnd, SW_SHOW);
  UpdateWindow(g_hwnd);

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  return 0;
}
