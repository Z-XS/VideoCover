#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <commctrl.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <thumbcache.h>
#include <memory>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <filesystem>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <cwctype>
#include <thread>
#include <atomic>
#include <unordered_map>
#include "cover_cache.h"
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "comctl32.lib")
using namespace Gdiplus;
namespace fs = std::filesystem;

static HWND gMain, gPreview, gInfo, gPath, gTime, gStatus, gPreviewBtn, gSaveBtn, gCopyBtn, gBatchBtn, gProgress;
static HWND gChooseVideoBtn = nullptr, gChooseFolderBtn = nullptr;
static HWND gThemeBtn = nullptr;
static HWND gSettingsButton = nullptr;
static HWND gQuickTimeBtns[4] = {};
static HWND gSettingsCloseBtn = nullptr;
static HFONT gEditFont = nullptr;
static HFONT gTimeFont = nullptr;
static HFONT gStatusFont = nullptr;
static HBRUSH gWindowBrush = nullptr;
static HBRUSH gSurfaceBrush = nullptr;
static bool gDarkTheme = false;
static std::unique_ptr<Bitmap> gLogoBitmap;
static HICON gLogoIcon = nullptr;
static size_t gFolderVideoCount = 0;
static bool gGenerationRunning = false;
static HWND gSettingsWindow = nullptr;
static HWND gScanProgress = nullptr;
static HWND gScanStatus = nullptr;
static HWND gScanButton = nullptr;
static std::atomic_bool gScanRunning{false};
static constexpr UINT WM_VC_SCAN_PROGRESS = WM_APP + 41;
static constexpr UINT WM_VC_SCAN_DONE = WM_APP + 42;
static constexpr int ID_SETTINGS_CLEAR = 204;
static constexpr int ID_SETTINGS_REFRESH_MISSING = 205;
static constexpr int ID_SETTINGS_UNINSTALL = 206;
static constexpr int ID_SETTINGS_MIGRATE = 208;
static constexpr int ID_SETTINGS_CLOSE = 209;
static constexpr int ID_QUICK_TIME_FIRST = 115;
static constexpr const wchar_t* kQuickTimeLabels[4] = { L"0s", L"5s", L"10s", L"20s" };
static constexpr const wchar_t* kQuickTimeValues[4] = { L"0.000", L"5.000", L"10.000", L"20.000" };
static constexpr int ID_THEME_TOGGLE = 119;
static constexpr int ID_LOGO_RCDATA = 101;
static constexpr UINT_PTR SUBCLASS_OWNER_BUTTON = 1;
static constexpr UINT_PTR SUBCLASS_PROGRESS = 2;
struct ScanResult { size_t scanned{}; size_t refreshed{}; size_t nativeFallback{}; bool failed{}; };

static void LayoutMainControls();
static void LayoutSettingsControls(HWND h, int width, int height);
static void UpdateUiBrushes();
static LRESULT CALLBACK OwnerButtonSubclassProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref);
static LRESULT CALLBACK ModernProgressProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref);

static BOOL CALLBACK SetChildControlsEnabled(HWND child, LPARAM enabled) {
    const int id = GetDlgCtrlID(child);
    // Keep the scan animation and live status readable while every action is locked.
    if (id != 207 && child != gScanStatus) EnableWindow(child, enabled ? TRUE : FALSE);
    return TRUE;
}
static void SetScanUiLocked(bool locked) {
    // The settings window is modal and already blocks the main window. Do not
    // alter the underlying main-window controls while a settings scan runs.
    if (gSettingsWindow) EnumChildWindows(gSettingsWindow, SetChildControlsEnabled, locked ? FALSE : TRUE);
    if (gScanProgress) EnableWindow(gScanProgress, TRUE);
    if (gScanStatus) EnableWindow(gScanStatus, TRUE);
}
static ULONG_PTR gGdiToken{};
static std::wstring gVideo, gFolder, gPreviewFile;
static std::unique_ptr<Bitmap> gBitmap;
static bool gFolderMode=false;
static DWORD gLastExitCode=0;
static std::wstring gLastOutput;
static std::wstring gErrorDetails;
static unsigned long long gPreviewSeq=0;

// Lock source-selection buttons during preview and batch generation.
class GenerationUiLock {
    bool visualLock = true;
public:
    explicit GenerationUiLock(bool lockSelectionButtons = true) : visualLock(lockSelectionButtons) {
        gGenerationRunning = true;
        if (visualLock) {
            if (gChooseVideoBtn) EnableWindow(gChooseVideoBtn, FALSE);
            if (gChooseFolderBtn) EnableWindow(gChooseFolderBtn, FALSE);
        }
    }
    ~GenerationUiLock() {
        if (visualLock) {
            if (gChooseVideoBtn) EnableWindow(gChooseVideoBtn, TRUE);
            if (gChooseFolderBtn) EnableWindow(gChooseFolderBtn, TRUE);
        }
        gGenerationRunning = false;
    }
    GenerationUiLock(const GenerationUiLock&) = delete;
    GenerationUiLock& operator=(const GenerationUiLock&) = delete;
};

std::wstring ExeDir(){ wchar_t b[MAX_PATH]{}; GetModuleFileNameW(nullptr,b,MAX_PATH); return fs::path(b).parent_path().wstring(); }
std::wstring QuoteArg(const std::wstring& value){
    // Windows CreateProcess command-line quoting rules (no cmd.exe involved).
    std::wstring out=L"\""; size_t slashes=0;
    for(wchar_t ch:value){
        if(ch==L'\\'){ ++slashes; continue; }
        if(ch==L'\"'){ out.append(slashes*2+1,L'\\'); out+=L'\"'; slashes=0; continue; }
        out.append(slashes,L'\\'); slashes=0; out+=ch;
    }
    out.append(slashes*2,L'\\'); out+=L'\"'; return out;
}
std::wstring DecodeOutput(const std::string& out){
    if(out.empty()) return L"";
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,out.data(),(int)out.size(),nullptr,0);
    UINT cp=CP_UTF8;
    if(n<=0){ cp=GetACP(); n=MultiByteToWideChar(cp,0,out.data(),(int)out.size(),nullptr,0); }
    if(n<=0) return L"(无法解码工具输出)";
    std::wstring w(n,L'\0'); MultiByteToWideChar(cp,0,out.data(),(int)out.size(),w.data(),n); return w;
}
std::wstring RunTool(const std::wstring& exe,const std::vector<std::wstring>& args){
    gLastExitCode=ERROR_GEN_FAILURE; gLastOutput.clear();
    SECURITY_ATTRIBUTES sa{sizeof(sa),nullptr,TRUE}; HANDLE rd=nullptr,wr=nullptr;
    if(!CreatePipe(&rd,&wr,&sa,0)) { gLastExitCode=GetLastError(); return L""; }
    SetHandleInformation(rd,HANDLE_FLAG_INHERIT,0);
    STARTUPINFOW si{}; si.cb=sizeof(si); si.dwFlags=STARTF_USESTDHANDLES|STARTF_USESHOWWINDOW;
    si.wShowWindow=SW_HIDE; si.hStdOutput=wr; si.hStdError=wr; si.hStdInput=GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    std::wstring command=QuoteArg(exe);
    for(const auto& a:args){ command+=L" "; command+=QuoteArg(a); }
    std::vector<wchar_t> mutableCommand(command.begin(),command.end()); mutableCommand.push_back(L'\0');
    std::wstring workdir=ExeDir();
    BOOL ok=CreateProcessW(exe.c_str(),mutableCommand.data(),nullptr,nullptr,TRUE,CREATE_NO_WINDOW,nullptr,workdir.c_str(),&si,&pi);
    CloseHandle(wr);
    std::string output;
    if(ok){
        char buf[8192]; DWORD got=0;
        while(ReadFile(rd,buf,sizeof(buf),&got,nullptr) && got) output.append(buf,got);
        WaitForSingleObject(pi.hProcess,INFINITE); GetExitCodeProcess(pi.hProcess,&gLastExitCode);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    } else { gLastExitCode=GetLastError(); }
    CloseHandle(rd); gLastOutput=DecodeOutput(output);
    if(!ok){ wchar_t e[96]{}; swprintf_s(e,L"CreateProcessW 启动失败，Windows 错误码：%lu",(unsigned long)gLastExitCode); gLastOutput=e; }
    return gLastOutput;
}
std::wstring FindTool(const wchar_t* name){
    std::error_code ec;
    fs::path base=ExeDir();
    fs::path candidates[]={base/name,base/L"tools"/name,fs::current_path(ec)/name};
    for(const auto& p:candidates) if(fs::exists(p,ec) && !ec) return p.wstring();
    wchar_t found[MAX_PATH]{};
    if(SearchPathW(nullptr,name,nullptr,MAX_PATH,found,nullptr)>0) return found;
    return name;
}

bool SaveCompressedJpeg(const std::wstring& sourcePath, const fs::path& destination) {
    Bitmap source(sourcePath.c_str(), FALSE);
    if (source.GetLastStatus() != Ok) return false;
    UINT sw = source.GetWidth(), sh = source.GetHeight();
    if (!sw || !sh) return false;
    const double scale = (std::min)(1.0, 320.0 / (std::max)(sw, sh));
    UINT dw = (std::max)(1u, static_cast<UINT>(std::lround(sw * scale)));
    UINT dh = (std::max)(1u, static_cast<UINT>(std::lround(sh * scale)));
    Bitmap resized(dw, dh, PixelFormat24bppRGB);
    if (resized.GetLastStatus() != Ok) return false;
    Graphics graphics(&resized);
    graphics.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    graphics.Clear(Color(255, 255, 255));
    if (graphics.DrawImage(&source, 0, 0, dw, dh) != Ok) return false;

    UINT bytes = 0, count = 0;
    if (GetImageEncodersSize(&count, &bytes) != Ok || !bytes) return false;
    std::vector<BYTE> storage(bytes);
    auto* codecs = reinterpret_cast<ImageCodecInfo*>(storage.data());
    if (GetImageEncoders(count, bytes, codecs) != Ok) return false;
    CLSID jpegClsid{}; bool found = false;
    for (UINT i = 0; i < count; ++i) {
        if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0) { jpegClsid = codecs[i].Clsid; found = true; break; }
    }
    if (!found) return false;
    ULONG quality = 60;
    EncoderParameters params{};
    params.Count = 1;
    params.Parameter[0].Guid = EncoderQuality;
    params.Parameter[0].Type = EncoderParameterValueTypeLong;
    params.Parameter[0].NumberOfValues = 1;
    params.Parameter[0].Value = &quality;
    return resized.Save(destination.c_str(), &jpegClsid, &params) == Ok;
}

// Invalidate only one video item in Explorer. This deliberately avoids
// IThumbnailCache::Clear(), which would evict thumbnails belonging to unrelated files.
static void NotifyVideoThumbnailRemoved(const std::wstring& videoPath) {
    if (videoPath.empty()) return;
    // Force extraction for this one Shell item only. The VideoCover provider
    // now has no JPEG to return, so Explorer can discard the former custom cover.
    HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = (initHr == S_OK || initHr == S_FALSE);
    if (SUCCEEDED(initHr)) {
        IShellItem* item = nullptr;
        IThumbnailCache* cache = nullptr;
        ISharedBitmap* bitmap = nullptr;
        WTS_CACHEFLAGS cacheFlags{};
        WTS_THUMBNAILID thumbnailId{};
        HRESULT itemHr = SHCreateItemFromParsingName(videoPath.c_str(), nullptr, IID_PPV_ARGS(&item));
        HRESULT cacheHr = CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&cache));
        if (SUCCEEDED(itemHr) && SUCCEEDED(cacheHr) && item && cache) {
            cache->GetThumbnail(item, 320, WTS_FORCEEXTRACTION | WTS_SCALETOREQUESTEDSIZE,
                                &bitmap, &cacheFlags, &thumbnailId);
        }
        if (bitmap) bitmap->Release();
        if (cache) cache->Release();
        if (item) item->Release();
    }
    if (uninitialize) CoUninitialize();
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, videoPath.c_str(), nullptr);
}

void NotifyVideoThumbnailChanged(const std::wstring& videoPath) {
    if (videoPath.empty()) return;

    // The JPG cache must already have been replaced before this function runs.
    // Force this item's extraction first, then notify Explorer. Sending the
    // notification first can start a competing refresh and briefly cache the
    // video's original thumbnail while the forced extraction is in progress.
    HRESULT initHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninitialize = (initHr == S_OK || initHr == S_FALSE);
    if (SUCCEEDED(initHr)) {
        IShellItem* item = nullptr;
        IThumbnailCache* cache = nullptr;
        ISharedBitmap* bitmap = nullptr;
        WTS_CACHEFLAGS cacheFlags{};
        WTS_THUMBNAILID thumbnailId{};
        HRESULT itemHr = SHCreateItemFromParsingName(videoPath.c_str(), nullptr, IID_PPV_ARGS(&item));
        HRESULT cacheHr = CoCreateInstance(CLSID_LocalThumbnailCache, nullptr, CLSCTX_INPROC_SERVER,
                                           IID_PPV_ARGS(&cache));
        if (SUCCEEDED(itemHr) && SUCCEEDED(cacheHr) && item && cache) {
            cache->GetThumbnail(item, 320, WTS_FORCEEXTRACTION | WTS_SCALETOREQUESTEDSIZE,
                                &bitmap, &cacheFlags, &thumbnailId);
        }
        if (bitmap) bitmap->Release();
        if (cache) cache->Release();
        if (item) item->Release();
    }
    if (uninitialize) CoUninitialize();

    // Repaint open Explorer windows only after forced extraction has completed.
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSH, videoPath.c_str(), nullptr);
}

bool EnsureShellExtensionRegistered(){
    const std::wstring clsidKey=L"Software\\Classes\\CLSID\\{7D9F7E21-6D4A-4E89-9A5B-317C824E11A6}\\InprocServer32";
    fs::path dll=fs::path(ExeDir())/L"shell_extension"/L"VideoCoverShell.dll";
    std::error_code ec;
    if(!fs::exists(dll,ec)){
        MessageBoxW(nullptr,L"没有找到 shell_extension\\VideoCoverShell.dll。\n主程序仍可生成封面，但资源管理器自定义缩略图暂不可用。",L"VideoCover - 缩略图组件缺失",MB_OK|MB_ICONWARNING);
        return false;
    }
    wchar_t registered[32768]{}; DWORD bytes=sizeof(registered); DWORD type=0;
    LONG query=RegGetValueW(HKEY_CURRENT_USER,clsidKey.c_str(),nullptr,RRF_RT_REG_SZ,&type,registered,&bytes);
    const wchar_t* extensions[] = { L".mp4", L".m4v", L".mov", L".mkv", L".avi", L".wmv", L".flv", L".webm", L".ts", L".m2ts", L".mpg", L".mpeg", L".3gp", L".mts", L".vob", L".ogv", L".asf" };
    bool allMappingsReady = true;
    for (const wchar_t* ext : extensions) {
        const std::wstring mappingKey = L"Software\\Classes\\" + std::wstring(ext) + L"\\ShellEx\\{E357FCCD-A995-4576-B01F-234630154E96}";
        wchar_t mapping[128]{}; DWORD mappingBytes = sizeof(mapping); DWORD mappingType = 0;
        LONG mappingQuery = RegGetValueW(HKEY_CURRENT_USER, mappingKey.c_str(), nullptr,
                                         RRF_RT_REG_SZ, &mappingType, mapping, &mappingBytes);
        if (mappingQuery != ERROR_SUCCESS) {
            const std::wstring skippedKey = L"Software\\VideoCover\\SkippedExtensions\\" + std::wstring(ext);
            DWORD skipped = 0, skippedBytes = sizeof(skipped), skippedType = 0;
            LONG skippedQuery = RegGetValueW(HKEY_CURRENT_USER, skippedKey.c_str(), nullptr,
                                             RRF_RT_REG_DWORD, &skippedType, &skipped, &skippedBytes);
            if (skippedQuery != ERROR_SUCCESS || skipped != 1) {
                allMappingsReady = false;
                break;
            }
        }
    }
    if (query == ERROR_SUCCESS && _wcsicmp(registered, dll.c_str()) == 0 && allMappingsReady) return true;

    wchar_t systemDir[MAX_PATH]{};
    UINT n=GetSystemDirectoryW(systemDir,MAX_PATH);
    if(!n || n>=MAX_PATH){
        MessageBoxW(nullptr,L"无法定位 Windows 系统目录，未能自动注册缩略图组件。",L"VideoCover",MB_OK|MB_ICONWARNING);
        return false;
    }
    fs::path regsvr=fs::path(systemDir)/L"regsvr32.exe";
    std::wstring command=QuoteArg(regsvr.wstring())+L" /s "+QuoteArg(dll.wstring());
    std::vector<wchar_t> mutableCommand(command.begin(),command.end()); mutableCommand.push_back(L'\0');
    STARTUPINFOW si{}; si.cb=sizeof(si); PROCESS_INFORMATION pi{};
    if(!CreateProcessW(nullptr,mutableCommand.data(),nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,ExeDir().c_str(),&si,&pi)){
        DWORD error=GetLastError();
        MessageBoxW(nullptr,(L"自动注册缩略图组件失败。Windows 错误码："+std::to_wstring(error)+L"\n你仍可使用主程序生成封面。可稍后运行 shell_extension\\register.bat。" ).c_str(),L"VideoCover",MB_OK|MB_ICONWARNING);
        return false;
    }
    WaitForSingleObject(pi.hProcess,15000); DWORD exitCode=ERROR_TIMEOUT;
    if(GetExitCodeProcess(pi.hProcess,&exitCode) && exitCode==STILL_ACTIVE){ TerminateProcess(pi.hProcess,ERROR_TIMEOUT); exitCode=ERROR_TIMEOUT; }
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    if(exitCode!=0){
        MessageBoxW(nullptr,(L"缩略图组件自动注册未成功，regsvr32 退出码："+std::to_wstring(exitCode)+L"\n主程序仍可使用；可检查 shell_extension\\VideoCoverShell.dll。" ).c_str(),L"VideoCover",MB_OK|MB_ICONWARNING);
        return false;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED,SHCNF_IDLIST,nullptr,nullptr);
    return true;
}

std::wstring GetField(const std::wstring& data,const std::wstring& key){ std::wistringstream in(data); std::wstring line; while(std::getline(in,line)){ auto pos=line.find(L'='); if(pos!=std::wstring::npos && line.substr(0,pos)==key) return line.substr(pos+1); } return L"未知"; }
std::wstring FormatDuration(const std::wstring& s){ try { double v=std::stod(s); int sec=(int)v; wchar_t b[80]; swprintf_s(b,L"%02d:%02d:%02d",sec/3600,(sec/60)%60,sec%60); return b; } catch(...) { return L"未知"; } }
std::wstring FormatContainer(const std::wstring& raw,const fs::path& p){ std::wstring v=raw; auto comma=v.find(L','); if(comma!=std::wstring::npos) v=v.substr(0,comma); if(v==L"未知" || v.empty()) v=p.extension().wstring(); std::transform(v.begin(),v.end(),v.begin(),towupper); if(!v.empty() && v[0]==L'.') v.erase(v.begin()); return v.empty()?L"未知":v; }
std::wstring VideoInfo(const fs::path& p){
    std::error_code ec; auto bytes=fs::file_size(p,ec); double mb=ec?0.0:(double)bytes/1024/1024;
    auto d=RunTool(FindTool(L"ffprobe.exe"),{L"-v",L"error",L"-select_streams",L"v:0",L"-show_entries",L"stream=codec_name,width,height,r_frame_rate:format=duration",L"-of",L"default=noprint_wrappers=1:nokey=0",p.wstring()});
    auto codec=GetField(d,L"codec_name"),w=GetField(d,L"width"),h=GetField(d,L"height"),fps=GetField(d,L"r_frame_rate"),dur=GetField(d,L"duration");
    if(d.empty() || gLastExitCode!=0){ wchar_t size[64]; swprintf_s(size,L"%.2f MB",mb); return L"文件名："+p.filename().wstring()+L"\r\n文件大小："+size+L"\r\n\r\n无法读取视频详细信息。\r\n请确认 ffprobe.exe 与软件 EXE 放在同一文件夹，且该视频可正常读取。\r\n诊断信息："+(gLastOutput.empty()?L"ffprobe 没有返回信息":gLastOutput); }
    if(fps!=L"未知"){ auto slash=fps.find(L'/'); if(slash!=std::wstring::npos){ try { double a=std::stod(fps.substr(0,slash)),b=std::stod(fps.substr(slash+1)); if(b) { wchar_t t[32]; swprintf_s(t,L"%.2f FPS",a/b); fps=t; } }catch(...){} } }
    wchar_t size[80]; swprintf_s(size,L"%.2f MB",mb);
    std::wstring ext=p.extension().wstring(); if(!ext.empty() && ext[0]==L'.') ext.erase(0,1); std::transform(ext.begin(),ext.end(),ext.begin(),towupper); if(ext.empty()) ext=L"未知";
    return L"文件名："+p.filename().wstring()+L"\r\n文件大小："+size+L"\r\n视频时长："+FormatDuration(dur)+L"\r\n分辨率："+w+L" × "+h+L"\r\n帧率："+fps+L"\r\n封装格式："+ext+L"\r\n视频编码："+codec;
}
bool IsVideo(const fs::path& p){ std::wstring e=p.extension().wstring(); std::transform(e.begin(),e.end(),e.begin(),towlower); const wchar_t* ex[]={L".mp4",L".mkv",L".avi",L".mov",L".wmv",L".flv",L".webm",L".m4v",L".ts",L".m2ts",L".mpeg",L".mpg",L".3gp",L".mts",L".vob",L".ogv",L".asf"}; for(auto x:ex) if(e==x) return true; return false; }

static bool SameVideoPath(const fs::path& left, const fs::path& right) {
    std::error_code leftError, rightError;
    fs::path a = fs::absolute(left, leftError);
    fs::path b = fs::absolute(right, rightError);
    if (leftError) a = left;
    if (rightError) b = right;
    std::wstring aw = a.lexically_normal().wstring();
    std::wstring bw = b.lexically_normal().wstring();
    std::replace(aw.begin(), aw.end(), L'/', L'\\');
    std::replace(bw.begin(), bw.end(), L'/', L'\\');
    return _wcsicmp(aw.c_str(), bw.c_str()) == 0;
}

static bool IsManagedCoverForVideo(const fs::path& cover, const fs::path& video) {
    if (!vc_cache::IsManagedCoverFile(cover)) return false;
    fs::path recordedSource;
    if (!vc_cache::ReadSourceVideo(cover, recordedSource)) return false;
    return SameVideoPath(recordedSource, video);
}
void SetStatus(const std::wstring& s){ SetWindowTextW(gStatus,s.c_str()); }
void HideCopyError(){
    if(gCopyBtn){ ShowWindow(gCopyBtn,SW_HIDE); EnableWindow(gCopyBtn,FALSE); }
    if(gMain){ LayoutMainControls(); InvalidateRect(gMain,nullptr,FALSE); }
}
void ShowCopyError(const std::wstring& details){
    gErrorDetails=details;
    if(gCopyBtn){ SetWindowTextW(gCopyBtn,L"复制错误"); ShowWindow(gCopyBtn,SW_SHOW); EnableWindow(gCopyBtn,TRUE); }
    if(gMain){ LayoutMainControls(); InvalidateRect(gMain,nullptr,FALSE); }
}
void ClearPreview(){ gBitmap.reset(); if(!gPreviewFile.empty()){ std::error_code ec; fs::remove(gPreviewFile,ec); } gPreviewFile.clear(); InvalidateRect(gPreview,nullptr,TRUE); EnableWindow(gSaveBtn,FALSE); HideCopyError(); gErrorDetails.clear(); }
bool ProbeDurationSeconds(const fs::path& file,double& seconds,std::wstring& diagnostic);

void RefreshPreview(){
    if(gFolderMode || gVideo.empty()){ SetStatus(L"当前为文件夹模式，请先选择单个视频"); return; }
    wchar_t t[128]{}; GetWindowTextW(gTime,t,128); std::wstring stamp=t; if(stamp.empty()) stamp=L"0";
    double requestedSeconds=0;
    try { size_t used=0; requestedSeconds=std::stod(stamp,&used); if(used!=stamp.size() || requestedSeconds<0 || !std::isfinite(requestedSeconds)){ SetStatus(L"截取时间格式不正确，请输入非负秒数，例如 5.250"); ShowCopyError(L"截取时间格式不正确："+stamp); return; } }
    catch(...){ SetStatus(L"截取时间格式不正确，请输入非负秒数，例如 5.250"); ShowCopyError(L"截取时间格式不正确："+stamp); return; }

    GenerationUiLock generationUiLock;

    // Validate the requested timestamp before invoking FFmpeg. At the exact duration
    // there may be no decodable frame left, so treat >= duration as out of range.
    double durationSeconds=0; std::wstring probeDiagnostic;
    if(!ProbeDurationSeconds(fs::path(gVideo),durationSeconds,probeDiagnostic)){
        std::wstring message=L"无法读取该视频的时长，因此暂时不能生成预览。\n\n请确认 ffprobe.exe 与软件放在同一目录，且视频文件可正常读取。";
        MessageBoxW(gMain,message.c_str(),L"无法检查视频时长",MB_OK|MB_ICONERROR);
        SetStatus(L"无法读取视频时长，未生成预览");
        ShowCopyError(L"VideoCover 单视频时长检查失败\r\n视频文件："+gVideo+L"\r\nffprobe 路径："+FindTool(L"ffprobe.exe")+L"\r\n诊断信息：\r\n"+(probeDiagnostic.empty()?L"无错误输出":probeDiagnostic));
        return;
    }
    if(requestedSeconds>=durationSeconds){
        wchar_t req[64]{},dur[64]{}; swprintf_s(req,L"%.3f",requestedSeconds); swprintf_s(dur,L"%.3f",durationSeconds);
        std::wstring message=L"截取时间超出视频时长，未生成预览。\n\n设置时间："+std::wstring(req)+L" 秒\n视频时长："+dur+L" 秒\n\n请输入小于视频时长的时间。";
        MessageBoxW(gMain,message.c_str(),L"截取时间超出视频时长",MB_OK|MB_ICONWARNING);
        SetStatus(L"截取时间超出视频时长，未生成预览；原封面未更改");
        ShowCopyError(L"VideoCover 单视频截取时间超出视频时长\r\n视频文件："+gVideo+L"\r\n设置时间："+stamp+L" 秒\r\n视频时长："+dur+L" 秒\r\n处理结果：已阻止生成，原封面未更改。");
        return;
    }

    // Release GDI+'s previous file handle before cleaning the old preview image.
    gBitmap.reset();
    if(!gPreviewFile.empty()){ std::error_code ec; fs::remove(gPreviewFile,ec); }
    gPreviewFile.clear(); InvalidateRect(gPreview,nullptr,TRUE); EnableWindow(gSaveBtn,FALSE); HideCopyError(); gErrorDetails.clear();

    // A unique output filename prevents FFmpeg from colliding with a still-open/stale JPG.
    fs::path out=fs::temp_directory_path()/(L"VideoCover_preview_"+std::to_wstring(GetCurrentProcessId())+L"_"+std::to_wstring(++gPreviewSeq)+L".jpg");
    SetStatus(L"正在截取预览画面…");
    std::wstring ffmpeg=FindTool(L"ffmpeg.exe");
    RunTool(ffmpeg,{L"-hide_banner",L"-loglevel",L"error",L"-y",L"-ss",stamp,L"-i",gVideo,L"-vf",L"scale=trunc(iw/2)*2:trunc(ih/2)*2,format=yuvj420p",L"-c:v",L"mjpeg",L"-threads:v",L"1",L"-pix_fmt",L"yuvj420p",L"-strict",L"unofficial",L"-frames:v",L"1",L"-q:v",L"2",out.wstring()});
    std::error_code ec; bool outputExists=fs::exists(out,ec) && !ec; auto outputSize=outputExists?fs::file_size(out,ec):0;
    if(gLastExitCode!=0 || !outputExists || outputSize==0){
        wchar_t ecbuf[64]{}; swprintf_s(ecbuf,L"%lu (0x%08lX)",(unsigned long)gLastExitCode,(unsigned long)gLastExitCode);
        std::wstring tail=gLastOutput; if(tail.size()>260) tail=tail.substr(tail.size()-260);
        SetStatus(L"预览失败，错误码 "+std::wstring(ecbuf)+L"。点击‘复制错误’可复制完整诊断信息。");
        std::wstring details=L"VideoCover 预览失败\r\n视频文件："+gVideo+L"\r\n截取时间（秒）："+stamp+L"\r\nFFmpeg 路径："+ffmpeg+L"\r\n退出码："+ecbuf+L"\r\n输出信息：\r\n"+(gLastOutput.empty()?L"（FFmpeg 没有返回错误文本）":gLastOutput);
        ShowCopyError(details);
        if(outputExists) fs::remove(out,ec);
        return;
    }
    gPreviewFile=out.wstring(); gBitmap.reset(Bitmap::FromFile(gPreviewFile.c_str())); InvalidateRect(gPreview,nullptr,TRUE);
    if(gBitmap && gBitmap->GetLastStatus()==Ok){ EnableWindow(gSaveBtn,TRUE); HideCopyError(); SetStatus(L"预览已更新，可以保存封面"); }
    else { gBitmap.reset(); fs::remove(out,ec); gPreviewFile.clear(); SetStatus(L"预览图片读取失败，点击‘复制错误’可复制诊断信息"); ShowCopyError(L"VideoCover 预览图片读取失败。\r\n视频文件："+gVideo+L"\r\n截取时间："+stamp+L"\r\n输出文件："+out.wstring()); }
}
void CopyErrorToClipboard(){ if(gErrorDetails.empty()) return; if(!OpenClipboard(gMain)){ SetStatus(L"无法打开剪贴板，请稍后重试"); return; } EmptyClipboard(); size_t bytes=(gErrorDetails.size()+1)*sizeof(wchar_t); HGLOBAL mem=GlobalAlloc(GMEM_MOVEABLE,bytes); if(!mem){ CloseClipboard(); SetStatus(L"复制失败：内存分配失败"); return; } void* ptr=GlobalLock(mem); if(!ptr){ GlobalFree(mem); CloseClipboard(); SetStatus(L"复制失败：无法锁定内存"); return; } memcpy(ptr,gErrorDetails.c_str(),bytes); GlobalUnlock(mem); if(!SetClipboardData(CF_UNICODETEXT,mem)){ GlobalFree(mem); CloseClipboard(); SetStatus(L"复制失败：系统剪贴板不可用"); return; } CloseClipboard(); SetStatus(L"错误信息已复制到剪贴板"); }
// ---------------- Modern Win32 presentation layer ----------------

struct UiPalette {
    Color app, window, surface, elevated, hover, active;
    Color border, borderStrong, text, secondary, muted;
    Color primary, primaryHover, primarySoft, primaryBorder;
    Color success, successSoft, preview;
    Color danger, dangerSoft, dangerBorder;
};

static Color UiColor(unsigned int rgb) {
    return Color(255, (rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

static Color MixUiColor(const Color& a, const Color& b, float amount) {
    auto mix = [amount](BYTE x, BYTE y) {
        return static_cast<BYTE>(std::lround(x + (y - x) * amount));
    };
    return Color(a.GetA(), mix(a.GetR(), b.GetR()), mix(a.GetG(), b.GetG()), mix(a.GetB(), b.GetB()));
}

static Color WithUiAlpha(const Color& color, BYTE alpha) {
    return Color(alpha, color.GetR(), color.GetG(), color.GetB());
}

static UiPalette GetUiPalette() {
    if (!gDarkTheme) {
        return {
            UiColor(0xEEF2F6), UiColor(0xFFFFFF), UiColor(0xF8FAFC), UiColor(0xFFFFFF),
            UiColor(0xF1F5F9), UiColor(0xE2E8F0), UiColor(0xE2E8F0), UiColor(0xCBD5E1),
            UiColor(0x0F172A), UiColor(0x475569), UiColor(0x94A3B8),
            UiColor(0x2563EB), UiColor(0x1D4ED8), UiColor(0xEFF6FF), UiColor(0xBFDBFE),
            UiColor(0x10B981), UiColor(0xECFDF5), UiColor(0x0F172A),
            UiColor(0xEF4444), UiColor(0xFEF2F2), UiColor(0xFECACA)
        };
    }
    return {
        UiColor(0x090D16), UiColor(0x111827), UiColor(0x1E293B), UiColor(0x1F2937),
        UiColor(0x293548), UiColor(0x334155), UiColor(0x2D3748), UiColor(0x475569),
        UiColor(0xF8FAFC), UiColor(0xCBD5E1), UiColor(0x64748B),
        UiColor(0x3B82F6), UiColor(0x60A5FA), UiColor(0x223657), UiColor(0x2B5483),
        UiColor(0x34D399), UiColor(0x1A3D3C), UiColor(0x020617),
        UiColor(0xF87171), UiColor(0x3A2530), UiColor(0x693C4A)
    };
}

static COLORREF UiColorRef(const Color& value) {
    return RGB(value.GetR(), value.GetG(), value.GetB());
}

static void UpdateUiBrushes() {
    if (gWindowBrush) { DeleteObject(gWindowBrush); gWindowBrush = nullptr; }
    if (gSurfaceBrush) { DeleteObject(gSurfaceBrush); gSurfaceBrush = nullptr; }
    const UiPalette p = GetUiPalette();
    gWindowBrush = CreateSolidBrush(UiColorRef(p.window));
    gSurfaceBrush = CreateSolidBrush(UiColorRef(p.surface));
}

static HFONT CreateUiControlFont(int pixelHeight, bool bold) {
    return CreateFontW(-pixelHeight, 0, 0, 0, bold ? FW_SEMIBOLD : FW_NORMAL, FALSE, FALSE, FALSE,
                       DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
}

static void AddUiRoundRect(GraphicsPath& path, const RectF& rect, float radius) {
    const float r = (std::max)(0.0f, (std::min)(radius, (std::min)(rect.Width, rect.Height) / 2.0f));
    if (r < 0.1f) {
        path.AddRectangle(rect);
        return;
    }
    const float d = r * 2.0f;
    path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
    path.AddArc(rect.GetRight() - d, rect.Y, d, d, 270.0f, 90.0f);
    path.AddArc(rect.GetRight() - d, rect.GetBottom() - d, d, d, 0.0f, 90.0f);
    path.AddArc(rect.X, rect.GetBottom() - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

static void FillUiRounded(Graphics& g, const RectF& rect, float radius, const Color& fill,
                          const Color& border = Color(0, 0, 0, 0)) {
    GraphicsPath path;
    AddUiRoundRect(path, rect, radius);
    if (fill.GetA() > 0) {
        SolidBrush brush(fill);
        g.FillPath(&brush, &path);
    }
    if (border.GetA() > 0) {
        Pen pen(border, 1.0f);
        g.DrawPath(&pen, &path);
    }
}

static void StrokeUiRounded(Graphics& g, const RectF& rect, float radius, const Color& border, float width = 1.0f) {
    GraphicsPath path;
    AddUiRoundRect(path, rect, radius);
    Pen pen(border, width);
    g.DrawPath(&pen, &path);
}

static void FillUiCircle(Graphics& g, float cx, float cy, float radius, const Color& color) {
    SolidBrush brush(color);
    g.FillEllipse(&brush, cx - radius, cy - radius, radius * 2.0f, radius * 2.0f);
}

static void DrawUiText(Graphics& g, const std::wstring& text, const RectF& rect, float px, int style,
                       const Color& color, StringAlignment align = StringAlignmentNear,
                       StringAlignment lineAlign = StringAlignmentCenter, bool ellipsis = true) {
    if (text.empty()) return;
    Font font(L"Microsoft YaHei UI", px, style, UnitPixel);
    StringFormat format;
    format.SetAlignment(align);
    format.SetLineAlignment(lineAlign);
    format.SetHotkeyPrefix(HotkeyPrefixNone);
    if (ellipsis) {
        format.SetTrimming(StringTrimmingEllipsisCharacter);
        format.SetFormatFlags(StringFormatFlagsNoWrap);
    }
    SolidBrush brush(color);
    g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, rect, &format, &brush);
}

static void DrawUiWrappedText(Graphics& g, const std::wstring& text, const RectF& rect, float px, int style,
                              const Color& color, StringAlignment align = StringAlignmentNear) {
    if (text.empty()) return;
    Font font(L"Microsoft YaHei UI", px, style, UnitPixel);
    StringFormat format;
    format.SetAlignment(align);
    format.SetLineAlignment(StringAlignmentCenter);
    format.SetTrimming(StringTrimmingEllipsisWord);
    SolidBrush brush(color);
    g.DrawString(text.c_str(), static_cast<INT>(text.size()), &font, rect, &format, &brush);
}

static float MeasureUiText(Graphics& g, const std::wstring& text, float px, int style) {
    if (text.empty()) return 0.0f;
    Font font(L"Microsoft YaHei UI", px, style, UnitPixel);
    StringFormat format;
    format.SetFormatFlags(StringFormatFlagsNoWrap | StringFormatFlagsMeasureTrailingSpaces);
    RectF bounds;
    g.MeasureString(text.c_str(), static_cast<INT>(text.size()), &font, PointF(0, 0), &format, &bounds);
    return bounds.Width;
}

enum class UiIcon { Folder, Clock, Info, Image, Refresh, Gear, Close, Theme, Video };

static void DrawUiIcon(Graphics& g, UiIcon icon, float x, float y, float size, const Color& color) {
    const float s = size / 20.0f;
    auto X = [x, s](float v) { return x + v * s; };
    auto Y = [y, s](float v) { return y + v * s; };
    Pen pen(color, (std::max)(1.35f, size / 13.0f));
    pen.SetLineJoin(LineJoinRound);
    pen.SetStartCap(LineCapRound);
    pen.SetEndCap(LineCapRound);
    SolidBrush brush(color);
    switch (icon) {
    case UiIcon::Folder: {
        PointF pts[] = { PointF(X(2), Y(16)), PointF(X(2), Y(5)), PointF(X(8), Y(5)),
                         PointF(X(10), Y(7)), PointF(X(18), Y(7)), PointF(X(18), Y(16)), PointF(X(2), Y(16)) };
        g.DrawLines(&pen, pts, 7);
        break;
    }
    case UiIcon::Clock:
        g.DrawEllipse(&pen, X(2), Y(2), 16 * s, 16 * s);
        g.DrawLine(&pen, X(10), Y(10), X(10), Y(5.5f));
        g.DrawLine(&pen, X(10), Y(10), X(14), Y(12.2f));
        break;
    case UiIcon::Info:
        g.DrawEllipse(&pen, X(2), Y(2), 16 * s, 16 * s);
        g.DrawLine(&pen, X(10), Y(9), X(10), Y(14));
        g.FillEllipse(&brush, X(9.1f), Y(5.6f), 1.8f * s, 1.8f * s);
        break;
    case UiIcon::Image: {
        g.DrawRectangle(&pen, X(2.5f), Y(2.5f), 15 * s, 15 * s);
        g.FillEllipse(&brush, X(6), Y(6), 2.2f * s, 2.2f * s);
        PointF pts[] = { PointF(X(4), Y(16)), PointF(X(8.5f), Y(11.2f)), PointF(X(11.5f), Y(13.8f)),
                         PointF(X(14), Y(11.5f)), PointF(X(17), Y(14.5f)) };
        g.DrawLines(&pen, pts, 5);
        break;
    }
    case UiIcon::Refresh:
        g.DrawArc(&pen, X(3), Y(3), 14 * s, 14 * s, 35, 125);
        g.DrawArc(&pen, X(3), Y(3), 14 * s, 14 * s, 215, 125);
        g.DrawLine(&pen, X(14.2f), Y(2.5f), X(17.2f), Y(2.5f));
        g.DrawLine(&pen, X(17.2f), Y(2.5f), X(17.2f), Y(5.5f));
        g.DrawLine(&pen, X(5.8f), Y(17.5f), X(2.8f), Y(17.5f));
        g.DrawLine(&pen, X(2.8f), Y(17.5f), X(2.8f), Y(14.5f));
        break;
    case UiIcon::Gear:
        g.DrawEllipse(&pen, X(7), Y(7), 6 * s, 6 * s);
        g.DrawEllipse(&pen, X(3.2f), Y(3.2f), 13.6f * s, 13.6f * s);
        for (int i = 0; i < 8; ++i) {
            const float angle = static_cast<float>(i) * 3.14159265f / 4.0f;
            g.DrawLine(&pen, X(10.0f + std::cos(angle) * 7.0f), Y(10.0f + std::sin(angle) * 7.0f),
                       X(10.0f + std::cos(angle) * 9.0f), Y(10.0f + std::sin(angle) * 9.0f));
        }
        break;
    case UiIcon::Close:
        g.DrawLine(&pen, X(5), Y(5), X(15), Y(15));
        g.DrawLine(&pen, X(15), Y(5), X(5), Y(15));
        break;
    case UiIcon::Theme:
        g.DrawEllipse(&pen, X(2.5f), Y(2.5f), 15 * s, 15 * s);
        g.FillPie(&brush, X(5.6f), Y(5.6f), 8.8f * s, 8.8f * s, 90.0f, 180.0f);
        break;
    case UiIcon::Video: {
        g.DrawRectangle(&pen, X(2), Y(4), 16 * s, 12 * s);
        PointF pts[] = { PointF(X(8.2f), Y(7.5f)), PointF(X(13.2f), Y(10)), PointF(X(8.2f), Y(12.5f)) };
        g.FillPolygon(&brush, pts, 3);
        break;
    }
    }
}

static void LoadLogoAsset() {
    HINSTANCE instance = GetModuleHandleW(nullptr);
    if (HRSRC resource = FindResourceW(instance, MAKEINTRESOURCEW(ID_LOGO_RCDATA), RT_RCDATA)) {
        DWORD size = SizeofResource(instance, resource);
        HGLOBAL loaded = LoadResource(instance, resource);
        const void* bytes = loaded ? LockResource(loaded) : nullptr;
        if (bytes && size > 0) {
            HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
            if (memory) {
                if (void* target = GlobalLock(memory)) {
                    memcpy(target, bytes, size);
                    GlobalUnlock(memory);
                    IStream* stream = nullptr;
                    if (SUCCEEDED(CreateStreamOnHGlobal(memory, TRUE, &stream)) && stream) {
                        Bitmap* bitmap = Bitmap::FromStream(stream);
                        if (bitmap && bitmap->GetLastStatus() == Ok) gLogoBitmap.reset(bitmap);
                        else delete bitmap;
                        stream->Release();
                    } else {
                        GlobalFree(memory);
                    }
                } else {
                    GlobalFree(memory);
                }
            }
        }
    }

    if (!gLogoBitmap) {
        const fs::path candidates[] = {
            fs::path(ExeDir()) / L"logo.png",
            fs::path(ExeDir()) / L"UI" / L"logo.png",
            fs::current_path() / L"UI" / L"logo.png",
            fs::path(ExeDir()).parent_path() / L"UI" / L"logo.png"
        };
        for (const auto& candidate : candidates) {
            std::error_code ec;
            if (!fs::exists(candidate, ec) || ec) continue;
            std::unique_ptr<Bitmap> bitmap(Bitmap::FromFile(candidate.c_str()));
            if (bitmap && bitmap->GetLastStatus() == Ok) {
                gLogoBitmap = std::move(bitmap);
                break;
            }
        }
    }

    if (gLogoBitmap && !gLogoIcon) gLogoBitmap->GetHICON(&gLogoIcon);
}

static void DrawBrandLogo(Graphics& g, const RectF& rect, const UiPalette& p) {
    if (gLogoBitmap && gLogoBitmap->GetLastStatus() == Ok) {
        GraphicsPath clip;
        AddUiRoundRect(clip, rect, 8.0f);
        const GraphicsState state = g.Save();
        g.SetClip(&clip);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.DrawImage(gLogoBitmap.get(), rect, 0, 0, gLogoBitmap->GetWidth(), gLogoBitmap->GetHeight(), UnitPixel);
        g.Restore(state);
        StrokeUiRounded(g, RectF(rect.X + 0.5f, rect.Y + 0.5f, rect.Width - 1.0f, rect.Height - 1.0f),
                        7.5f, WithUiAlpha(p.borderStrong, 175));
        return;
    }
    LinearGradientBrush gradient(rect, UiColor(0x3B82F6), UiColor(0x1D4ED8), 45.0f);
    FillUiRounded(g, rect, 8.0f, Color(0, 0, 0, 0));
    GraphicsPath path;
    AddUiRoundRect(path, rect, 8.0f);
    g.FillPath(&gradient, &path);
    DrawUiIcon(g, UiIcon::Video, rect.X + 7.0f, rect.Y + 7.0f, 18.0f, UiColor(0xFFFFFF));
}

struct MainLayout {
    int width{}, height{};
    int titleHeight{58};
    int bottomY{};
    RectF client, title, leftCard1, leftCard2, leftCard3, previewCard;
    RectF previewStage, previewSave, batch, progressTrack, percent;
    RectF themeButton, chooseVideo, chooseFolder, pathBox, timeInput, previewButton;
    RectF quickTime[4], settingsButton, statusBar, statusText, copyButton;
};

static MainLayout ComputeMainLayout(HWND h) {
    MainLayout layout;
    RECT client{};
    GetClientRect(h, &client);
    layout.width = client.right;
    layout.height = client.bottom;
    layout.client = RectF(0, 0, static_cast<float>(layout.width), static_cast<float>(layout.height));
    layout.title = RectF(0, 0, static_cast<float>(layout.width), 58.0f);
    const float mainTop = 76.0f;
    const float bottomHeight = 110.0f;
    layout.bottomY = layout.height - static_cast<int>(bottomHeight);
    const float mainBottom = static_cast<float>(layout.bottomY - 14);
    const float leftX = 20.0f;
    const float rightWidth = 490.0f;
    const float gap = 18.0f;
    const float leftWidth = layout.width - 40.0f - gap - rightWidth;
    const float rightX = leftX + leftWidth + gap;
    const float card1Y = mainTop;
    const float card1H = 131.0f;
    const float card2Y = card1Y + card1H + 14.0f;
    const float card2H = 113.0f;
    const float card3Y = card2Y + card2H + 14.0f;
    layout.leftCard1 = RectF(leftX, card1Y, leftWidth, card1H);
    layout.leftCard2 = RectF(leftX, card2Y, leftWidth, card2H);
    layout.leftCard3 = RectF(leftX, card3Y, leftWidth, mainBottom - card3Y);
    layout.previewCard = RectF(rightX, mainTop, rightWidth, mainBottom - mainTop);

    const float innerLeft = leftX + 16.0f;
    const float innerWidth = leftWidth - 32.0f;
    const float modeButtonWidth = (innerWidth - 10.0f) / 2.0f;
    layout.chooseVideo = RectF(innerLeft, card1Y + 42.0f, modeButtonWidth, 38.0f);
    layout.chooseFolder = RectF(innerLeft + modeButtonWidth + 10.0f, card1Y + 42.0f, modeButtonWidth, 38.0f);
    layout.pathBox = RectF(innerLeft, card1Y + 90.0f, innerWidth, 30.0f);

    const float previewButtonWidth = 96.0f;
    const float inputGroupWidth = innerWidth - previewButtonWidth - 10.0f;
    layout.previewButton = RectF(innerLeft + inputGroupWidth + 10.0f, card2Y + 40.0f, previewButtonWidth, 38.0f);
    layout.timeInput = RectF(innerLeft, card2Y + 40.0f, inputGroupWidth, 38.0f);
    const float chipWidths[4] = { 30.0f, 30.0f, 30.0f, 30.0f };
    float chipX = innerLeft;
    for (int i = 0; i < 4; ++i) {
        layout.quickTime[i] = RectF(chipX, card2Y + 84.0f, chipWidths[i], 20.0f);
        chipX += chipWidths[i] + 6.0f;
    }

    layout.previewStage = RectF(rightX + 12.0f, mainTop + 40.0f, rightWidth - 24.0f,
                                (mainBottom - mainTop) - 40.0f - 12.0f - 40.0f - 10.0f);
    layout.previewSave = RectF(rightX + rightWidth - 132.0f, mainBottom - 52.0f, 120.0f, 40.0f);

    layout.themeButton = RectF(static_cast<float>(layout.width - 54), 12.0f, 34.0f, 34.0f);
    layout.batch = RectF(20.0f, static_cast<float>(layout.bottomY + 12), 122.0f, 38.0f);
    layout.progressTrack = RectF(156.0f, static_cast<float>(layout.bottomY + 27),
                                 static_cast<float>(layout.width - 220), 8.0f);
    layout.percent = RectF(static_cast<float>(layout.width - 60), static_cast<float>(layout.bottomY + 14), 40.0f, 28.0f);

    const float statusY = static_cast<float>(layout.bottomY + 60);
    layout.settingsButton = RectF(20.0f, statusY, 80.0f, 34.0f);
    layout.statusBar = RectF(110.0f, statusY, static_cast<float>(layout.width - 130), 34.0f);
    layout.copyButton = RectF(layout.statusBar.GetRight() - 102.0f, statusY + 4.0f, 96.0f, 26.0f);
    const bool copyVisible = gCopyBtn && IsWindowVisible(gCopyBtn);
    layout.statusText = RectF(layout.statusBar.X + 26.0f, statusY + 3.0f,
                              copyVisible ? layout.copyButton.X - layout.statusBar.X - 34.0f
                                          : layout.statusBar.Width - 40.0f, 28.0f);
    return layout;
}

static RECT ToWindowRect(const RectF& rect) {
    return RECT{ static_cast<LONG>(std::lround(rect.X)), static_cast<LONG>(std::lround(rect.Y)),
                 static_cast<LONG>(std::lround(rect.GetRight())), static_cast<LONG>(std::lround(rect.GetBottom())) };
}

static void MoveWindowToRect(HWND control, const RectF& rect) {
    if (!control) return;
    const RECT r = ToWindowRect(rect);
    SetWindowPos(control, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
}

static void LayoutMainControls() {
    if (!gMain) return;
    const MainLayout l = ComputeMainLayout(gMain);
    MoveWindowToRect(gThemeBtn, l.themeButton);
    MoveWindowToRect(gChooseVideoBtn, l.chooseVideo);
    MoveWindowToRect(gChooseFolderBtn, l.chooseFolder);
    MoveWindowToRect(gPath, RectF(l.pathBox.X + 10.0f, l.pathBox.Y + 3.0f, l.pathBox.Width - 20.0f, 24.0f));
    MoveWindowToRect(gTime, RectF(l.timeInput.X + 10.0f, l.timeInput.Y + 3.0f, l.timeInput.Width - 50.0f, 31.0f));
    MoveWindowToRect(gPreviewBtn, l.previewButton);
    for (int i = 0; i < 4; ++i) MoveWindowToRect(gQuickTimeBtns[i], l.quickTime[i]);
    MoveWindowToRect(gPreview, l.previewStage);
    MoveWindowToRect(gSaveBtn, l.previewSave);
    MoveWindowToRect(gBatchBtn, l.batch);
    MoveWindowToRect(gProgress, l.progressTrack);
    MoveWindowToRect(gSettingsButton, l.settingsButton);
    MoveWindowToRect(gStatus, l.statusText);
    MoveWindowToRect(gCopyBtn, l.copyButton);
}

static void RefreshQuickTimeButtons() {
    for (HWND button : gQuickTimeBtns) {
        if (button) InvalidateRect(button, nullptr, FALSE);
    }
}

static RECT RectFromF(const RectF& rect) { return ToWindowRect(rect); }

static HWND CreateOwnerButton(HWND parent, const wchar_t* text, int id, const RectF& rect) {
    const RECT r = ToWindowRect(rect);
    HWND button = CreateWindowW(L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW,
                                r.left, r.top, r.right - r.left, r.bottom - r.top, parent,
                                reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (button) SetWindowSubclass(button, OwnerButtonSubclassProc, SUBCLASS_OWNER_BUTTON, 0);
    return button;
}

static LRESULT CALLBACK OwnerButtonSubclassProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    switch (m) {
    case WM_MOUSEMOVE:
        if (!GetPropW(h, L"VC_HOVER")) {
            SetPropW(h, L"VC_HOVER", reinterpret_cast<HANDLE>(1));
            TRACKMOUSEEVENT track{ sizeof(track), TME_LEAVE, h, 0 };
            TrackMouseEvent(&track);
            InvalidateRect(h, nullptr, FALSE);
        }
        break;
    case WM_MOUSELEAVE:
        RemovePropW(h, L"VC_HOVER");
        InvalidateRect(h, nullptr, FALSE);
        break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
    case WM_ENABLE:
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(h, nullptr, FALSE);
        break;
    }
    return DefSubclassProc(h, m, w, l);
}

struct UiProgressState {
    int position{0};
    int minimum{0};
    int maximum{100};
    bool marquee{false};
    float offset{0.0f};
};

static std::unordered_map<HWND, UiProgressState> gUiProgressStates;

static UiProgressState& ProgressStateFor(HWND h) {
    auto found = gUiProgressStates.find(h);
    if (found == gUiProgressStates.end()) found = gUiProgressStates.emplace(h, UiProgressState{}).first;
    return found->second;
}

static void PaintModernProgress(HWND h, HDC dc) {
    RECT rc{};
    GetClientRect(h, &rc);
    const UiProgressState& state = ProgressStateFor(h);
    const UiPalette p = GetUiPalette();
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.Clear(GetParent(h) == gMain ? p.surface : p.window);
    const RectF track(0, 0, static_cast<float>(rc.right), static_cast<float>(rc.bottom));
    const float radius = track.Height / 2.0f;
    const Color trackColor = gDarkTheme ? UiColor(0x334155) : UiColor(0xE2E8F0);
    FillUiRounded(g, track, radius, trackColor);
    GraphicsPath clip;
    AddUiRoundRect(clip, track, radius);
    const GraphicsState saved = g.Save();
    g.SetClip(&clip);
    if (state.marquee) {
        const float segmentWidth = (std::max)(54.0f, track.Width * 0.24f);
        const float start = (track.Width + segmentWidth) * state.offset - segmentWidth;
        const RectF segment(start, 0, segmentWidth, track.Height);
        LinearGradientBrush gradient(segment, p.primaryHover, UiColor(0x06B6D4), 0.0f);
        g.FillRectangle(&gradient, segment);
    } else {
        const float fraction = static_cast<float>(state.position - state.minimum) /
                               static_cast<float>((std::max)(1, state.maximum - state.minimum));
        const float fillWidth = track.Width * (std::max)(0.0f, (std::min)(1.0f, fraction));
        if (fillWidth > 0.5f) {
            const RectF fill(0, 0, fillWidth, track.Height);
            LinearGradientBrush gradient(fill, p.primaryHover, UiColor(0x06B6D4), 0.0f);
            g.FillRectangle(&gradient, fill);
        }
    }
    g.Restore(saved);
}

static LRESULT CALLBACK ModernProgressProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    UiProgressState& state = ProgressStateFor(h);
    switch (m) {
    case PBM_SETRANGE32:
        state.minimum = static_cast<int>(w);
        state.maximum = static_cast<int>(l);
        if (state.maximum <= state.minimum) state.maximum = state.minimum + 1;
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case PBM_SETPOS:
        state.position = static_cast<int>(w);
        InvalidateRect(h, nullptr, FALSE);
        if (GetParent(h) == gMain) InvalidateRect(gMain, nullptr, FALSE);
        return 0;
    case PBM_SETMARQUEE:
        state.marquee = w != 0;
        state.offset = 0.0f;
        if (state.marquee) SetTimer(h, 1, 25, nullptr);
        else KillTimer(h, 1);
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_TIMER:
        if (w == 1 && state.marquee) {
            state.offset += 0.035f;
            if (state.offset > 1.35f) state.offset = 0.0f;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        }
        break;
    case WM_ERASEBKGND:
        return 1;
    case WM_PRINTCLIENT:
        if (w) PaintModernProgress(h, reinterpret_cast<HDC>(w));
        return 0;
    case WM_PRINT:
        if (w) PaintModernProgress(h, reinterpret_cast<HDC>(w));
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        PaintModernProgress(h, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCDESTROY:
        gUiProgressStates.erase(h);
        break;
    }
    return DefSubclassProc(h, m, w, l);
}

static void InstallModernProgress(HWND h) {
    if (h) SetWindowSubclass(h, ModernProgressProc, SUBCLASS_PROGRESS, 0);
}

static LRESULT CALLBACK PreviewProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        RECT rc{};
        GetClientRect(h, &rc);
        const UiPalette p = GetUiPalette();
        Graphics g(dc);
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.SetInterpolationMode(InterpolationModeHighQualityBicubic);
        g.Clear(p.surface);
        const RectF stage(0.5f, 0.5f, rc.right - 1.0f, rc.bottom - 1.0f);
        FillUiRounded(g, stage, 8.0f, p.preview, WithUiAlpha(p.border, 185));
        if (gBitmap && gBitmap->GetLastStatus() == Ok) {
            GraphicsPath clip;
            AddUiRoundRect(clip, RectF(1.5f, 1.5f, rc.right - 3.0f, rc.bottom - 3.0f), 7.0f);
            const GraphicsState saved = g.Save();
            g.SetClip(&clip);
            const float availableW = static_cast<float>(rc.right) - 20.0f;
            const float availableH = static_cast<float>(rc.bottom) - 20.0f;
            const float bw = static_cast<float>(gBitmap->GetWidth());
            const float bh = static_cast<float>(gBitmap->GetHeight());
            const float scale = (std::min)(availableW / bw, availableH / bh);
            const float dw = bw * scale;
            const float dh = bh * scale;
            g.DrawImage(gBitmap.get(), (rc.right - dw) / 2.0f, (rc.bottom - dh) / 2.0f, dw, dh);
            g.Restore(saved);
        } else {
            const Color placeholder = gDarkTheme ? UiColor(0x8FA0B8) : UiColor(0xCBD5E1);
            DrawUiWrappedText(g, L"选择一个视频，然后点击「生成预览」\n截取画面将在这里显示",
                              RectF(20.0f, 16.0f, rc.right - 40.0f, rc.bottom - 32.0f), 13.5f,
                              FontStyleRegular, placeholder, StringAlignmentCenter);
        }
        EndPaint(h, &ps);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static std::wstring ReadControlText(HWND control) {
    if (!control) return {};
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(control, text.data(), length + 1);
    text.resize(wcslen(text.c_str()));
    return text;
}

static Color ButtonBackdrop(HWND parent, int id, const UiPalette& p) {
    if (parent == gSettingsWindow) {
        if (id == ID_SETTINGS_CLOSE) return p.surface;
        if (id == ID_SETTINGS_MIGRATE || id == ID_SETTINGS_CLEAR || id == ID_SETTINGS_REFRESH_MISSING) return p.surface;
        return p.window;
    }
    if (id == ID_THEME_TOGGLE) return p.surface;
    if (id == 101 || id == 102 || id == 105 || (id >= ID_QUICK_TIME_FIRST && id < ID_QUICK_TIME_FIRST + 4)) return p.surface;
    if (id == 106) return p.surface;
    if (id == 112 || id == 114) return p.surface;
    if (id == 110) return p.window;
    return p.window;
}

static void DrawOwnerButton(const DRAWITEMSTRUCT* draw) {
    if (!draw || draw->CtlType != ODT_BUTTON) return;
    HWND hwnd = draw->hwndItem;
    HWND parent = GetParent(hwnd);
    const int id = static_cast<int>(draw->CtlID);
    const UiPalette p = GetUiPalette();
    const Color backdrop = ButtonBackdrop(parent, id, p);
    const float width = static_cast<float>(draw->rcItem.right - draw->rcItem.left);
    const float height = static_cast<float>(draw->rcItem.bottom - draw->rcItem.top);
    const bool enabled = (draw->itemState & ODS_DISABLED) == 0;
    const bool pressed = (draw->itemState & ODS_SELECTED) != 0;
    const bool hovered = GetPropW(hwnd, L"VC_HOVER") != nullptr;
    wchar_t buffer[256]{};
    GetWindowTextW(hwnd, buffer, 256);
    const std::wstring text = buffer;

    Graphics g(draw->hDC);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(backdrop);

    const bool isChip = id >= ID_QUICK_TIME_FIRST && id < ID_QUICK_TIME_FIRST + 4;
    wchar_t timeValue[128]{};
    if (gTime) GetWindowTextW(gTime, timeValue, 128);
    const bool chipSelected = isChip && wcscmp(timeValue, kQuickTimeValues[id - ID_QUICK_TIME_FIRST]) == 0;
    const bool isPrimary = id == 105 || id == 112 || id == ID_SETTINGS_MIGRATE;
    const bool isIcon = id == ID_THEME_TOGGLE || id == ID_SETTINGS_CLOSE;
    const bool isMode = id == 101 || id == 102;
    const bool isDanger = id == 206 || id == 110;
    const float radius = isChip ? 5.0f : 8.0f;
    const RectF box(0.5f, 0.5f, width - 1.0f, height - 1.0f);

    if (isIcon) {
        Color fill = hovered ? p.hover : p.elevated;
        Color border = hovered ? p.borderStrong : p.border;
        Color iconColor = gDarkTheme ? p.primaryHover : p.secondary;
        if (!enabled) {
            fill = MixUiColor(p.elevated, backdrop, 0.48f);
            border = p.border;
            iconColor = p.muted;
        }
        if (id == ID_SETTINGS_CLOSE && hovered && enabled) {
            fill = p.dangerSoft;
            border = p.dangerBorder;
            iconColor = p.danger;
        }
        FillUiRounded(g, box, 8.0f, fill, border);
        const float iconSize = 16.0f;
        DrawUiIcon(g, id == ID_SETTINGS_CLOSE ? UiIcon::Close : UiIcon::Theme,
                   (width - iconSize) / 2.0f, (height - iconSize) / 2.0f, iconSize, iconColor);
        if ((draw->itemState & ODS_FOCUS) && enabled) {
            StrokeUiRounded(g, RectF(2.5f, 2.5f, width - 5.0f, height - 5.0f), 6.0f, WithUiAlpha(p.primary, 130));
        }
        return;
    }

    Color fill = p.elevated;
    Color border = p.border;
    Color textColor = p.text;
    int textStyle = FontStyleRegular;
    float fontSize = isChip ? 10.5f : 13.0f;
    if (isMode && ((id == 101 && !gFolderMode) || (id == 102 && gFolderMode))) {
        fill = p.primarySoft;
        border = p.primary;
        textColor = p.primary;
        textStyle = FontStyleBold;
    } else if (isPrimary) {
        fill = hovered ? p.primaryHover : p.primary;
        border = fill;
        textColor = UiColor(0xFFFFFF);
        textStyle = FontStyleBold;
    } else if (isDanger) {
        fill = p.dangerSoft;
        border = p.dangerBorder;
        textColor = p.danger;
        if (hovered && enabled) {
            fill = p.danger;
            border = p.danger;
            textColor = UiColor(0xFFFFFF);
        }
    } else if (id == 114) {
        fill = hovered ? p.hover : p.elevated;
        border = hovered ? p.borderStrong : p.border;
    } else if (isChip) {
        fill = hovered ? p.hover : p.elevated;
        border = hovered ? p.primary : p.border;
        textColor = hovered ? p.primary : p.secondary;
        if (chipSelected) {
            fill = p.primarySoft;
            border = p.primary;
            textColor = p.primary;
        }
    }

    if (!enabled) {
        if (isPrimary) {
            fill = MixUiColor(p.primary, backdrop, 0.54f);
            border = fill;
            textColor = WithUiAlpha(UiColor(0xFFFFFF), 160);
        } else {
            fill = MixUiColor(fill, backdrop, 0.42f);
            border = MixUiColor(border, backdrop, 0.34f);
            textColor = WithUiAlpha(MixUiColor(textColor, backdrop, 0.48f), 165);
        }
    } else if (pressed) {
        fill = MixUiColor(fill, UiColor(0x000000), 0.08f);
    }

    FillUiRounded(g, box, radius, fill, border);

    if (id == 114) {
        const float textWidth = MeasureUiText(g, text, fontSize, textStyle);
        const float iconSize = 14.0f;
        const float gap = 6.0f;
        const float total = iconSize + gap + textWidth;
        const float startX = (width - total) / 2.0f;
        DrawUiIcon(g, UiIcon::Gear, startX, (height - iconSize) / 2.0f, iconSize, textColor);
        DrawUiText(g, text, RectF(startX + iconSize + gap, 0, textWidth + 8.0f, height),
                   fontSize, textStyle, textColor, StringAlignmentNear, StringAlignmentCenter);
    } else {
        DrawUiText(g, text, RectF(6.0f, 0, width - 12.0f, height), fontSize, textStyle, textColor,
                   StringAlignmentCenter, StringAlignmentCenter);
    }
    if ((draw->itemState & ODS_FOCUS) && enabled) {
        StrokeUiRounded(g, RectF(2.5f, 2.5f, width - 5.0f, height - 5.0f), (std::max)(3.0f, radius - 1.0f),
                        WithUiAlpha(p.primary, 115));
    }
}

static std::unordered_map<std::wstring, std::wstring> ParseInfoPairs(const std::wstring& text) {
    std::unordered_map<std::wstring, std::wstring> values;
    std::wstring line;
    auto trim = [](std::wstring value) {
        while (!value.empty() && (value.front() == L' ' || value.front() == L'\t')) value.erase(value.begin());
        while (!value.empty() && (value.back() == L' ' || value.back() == L'\t')) value.pop_back();
        return value;
    };
    for (size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == L'\n' || text[i] == L'\r') {
            if (!line.empty()) {
                const size_t colon = line.find(L'：');
                if (colon != std::wstring::npos) values[trim(line.substr(0, colon))] = trim(line.substr(colon + 1));
                line.clear();
            }
            if (i < text.size() && text[i] == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;
        } else {
            line.push_back(text[i]);
        }
    }
    return values;
}

static std::wstring InfoValue(const std::unordered_map<std::wstring, std::wstring>& values,
                              const wchar_t* key, const wchar_t* fallback = L"—") {
    const auto found = values.find(key);
    return found == values.end() || found->second.empty() ? std::wstring(fallback) : found->second;
}

static void DrawInfoCell(Graphics& g, const RectF& rect, const std::wstring& label, const std::wstring& value,
                         const UiPalette& p, bool highlight = false) {
    FillUiRounded(g, rect, 8.0f, p.window, p.border);
    DrawUiText(g, label, RectF(rect.X + 11.0f, rect.Y + 7.0f, rect.Width - 22.0f, 16.0f),
               11.0f, FontStyleRegular, p.muted);
    DrawUiText(g, value, RectF(rect.X + 11.0f, rect.Y + 24.0f, rect.Width - 22.0f, rect.Height - 29.0f),
               13.0f, FontStyleBold, highlight ? p.primary : p.text);
}

static void DrawSingleInfo(Graphics& g, const RectF& area, const std::wstring& rawInfo, const UiPalette& p) {
    if (rawInfo.empty()) {
        FillUiRounded(g, area, 8.0f, p.window, p.border);
        DrawUiText(g, L"选择单个视频或文件夹后，这里将显示详细信息",
                   RectF(area.X + 16.0f, area.Y, area.Width - 32.0f, area.Height),
                   12.5f, FontStyleRegular, p.muted, StringAlignmentCenter);
        return;
    }
    if (rawInfo.find(L"无法读取视频详细信息") != std::wstring::npos) {
        FillUiRounded(g, area, 8.0f, p.window, p.border);
        std::wstring display = rawInfo;
        size_t pos = 0;
        while ((pos = display.find(L"\r\n", pos)) != std::wstring::npos) {
            display.replace(pos, 2, L"\n");
        }
        DrawUiWrappedText(g, display, RectF(area.X + 12.0f, area.Y + 10.0f, area.Width - 24.0f, area.Height - 20.0f),
                          11.5f, FontStyleRegular, p.secondary);
        return;
    }
    const auto values = ParseInfoPairs(rawInfo);
    if (values.empty()) {
        FillUiRounded(g, area, 8.0f, p.window, p.border);
        DrawUiText(g, L"选择单个视频或文件夹后，这里将显示详细信息",
                   RectF(area.X + 16.0f, area.Y, area.Width - 32.0f, area.Height),
                   12.5f, FontStyleRegular, p.muted, StringAlignmentCenter);
        return;
    }
    const float gap = 8.0f;
    const float cellH = (area.Height - gap * 3.0f) / 4.0f;
    const float halfW = (area.Width - gap) / 2.0f;
    DrawInfoCell(g, RectF(area.X, area.Y, area.Width, cellH), L"文件名", InfoValue(values, L"文件名"), p);
    DrawInfoCell(g, RectF(area.X, area.Y + (cellH + gap), halfW, cellH), L"文件大小", InfoValue(values, L"文件大小"), p);
    DrawInfoCell(g, RectF(area.X + halfW + gap, area.Y + (cellH + gap), halfW, cellH), L"视频时长", InfoValue(values, L"视频时长"), p);
    DrawInfoCell(g, RectF(area.X, area.Y + (cellH + gap) * 2.0f, halfW, cellH), L"分辨率", InfoValue(values, L"分辨率"), p, true);
    DrawInfoCell(g, RectF(area.X + halfW + gap, area.Y + (cellH + gap) * 2.0f, halfW, cellH), L"帧率", InfoValue(values, L"帧率"), p);
    DrawInfoCell(g, RectF(area.X, area.Y + (cellH + gap) * 3.0f, halfW, cellH), L"封装格式", InfoValue(values, L"封装格式"), p);
    DrawInfoCell(g, RectF(area.X + halfW + gap, area.Y + (cellH + gap) * 3.0f, halfW, cellH), L"视频编码", InfoValue(values, L"视频编码"), p);
}

static void DrawFolderInfo(Graphics& g, const RectF& area, const std::wstring& rawInfo, const UiPalette& p) {
    const auto values = ParseInfoPairs(rawInfo);
    const float gap = 8.0f;
    const float statsHeight = (std::max)(112.0f, area.Height * 0.60f);
    const float statWidth = (area.Width - gap * 2.0f) / 3.0f;
    const std::wstring folder = InfoValue(values, L"文件夹");
    const std::wstring count = InfoValue(values, L"视频文件数量");
    const std::wstring total = InfoValue(values, L"视频总大小");
    auto drawStat = [&](float x, const wchar_t* label, const std::wstring& value, bool highlight) {
        const RectF cell(x, area.Y, statWidth, statsHeight);
        FillUiRounded(g, cell, 8.0f, p.window, p.border);
        DrawUiText(g, label, RectF(cell.X + 11.0f, cell.Y + 12.0f, cell.Width - 22.0f, 18.0f),
                   11.0f, FontStyleRegular, p.muted);
        DrawUiText(g, value, RectF(cell.X + 11.0f, cell.Y + 37.0f, cell.Width - 22.0f, 24.0f),
                   highlight ? 15.0f : 13.0f, FontStyleBold, highlight ? p.primary : p.text);
    };
    drawStat(area.X, L"文件夹", folder, false);
    drawStat(area.X + statWidth + gap, L"视频文件数量", count, true);
    drawStat(area.X + (statWidth + gap) * 2.0f, L"视频总大小", total, false);

    const float ruleY = area.Y + statsHeight + 8.0f;
    const RectF rule1(area.X, ruleY, area.Width, 30.0f);
    FillUiRounded(g, rule1, 7.0f, p.window, p.border);
    DrawUiText(g, L"统计范围：包含所有子文件夹", RectF(rule1.X + 10.0f, rule1.Y, rule1.Width - 20.0f, rule1.Height),
               11.5f, FontStyleRegular, p.secondary);
    const RectF rule2(area.X, rule1.GetBottom() + 6.0f, area.Width, area.GetBottom() - rule1.GetBottom() - 6.0f);
    FillUiRounded(g, rule2, 7.0f, p.window, p.border);
    DrawUiWrappedText(g, L"截取时间：使用左侧时间框，统一应用于所选文件夹及全部子文件夹",
                      RectF(rule2.X + 10.0f, rule2.Y + 2.0f, rule2.Width - 20.0f, rule2.Height - 4.0f),
                      11.5f, FontStyleRegular, p.secondary);
}

static void PaintMainWindow(HWND h, HDC dc) {
    const MainLayout l = ComputeMainLayout(h);
    const UiPalette p = GetUiPalette();
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(p.window);

    SolidBrush titleBrush(p.surface);
    g.FillRectangle(&titleBrush, l.title);
    SolidBrush bottomBrush(p.surface);
    g.FillRectangle(&bottomBrush, RectF(0, static_cast<float>(l.bottomY), l.client.Width, l.client.Height - l.bottomY));
    Pen separator(p.border, 1.0f);
    g.DrawLine(&separator, 0.0f, 57.5f, l.client.Width, 57.5f);
    g.DrawLine(&separator, 0.0f, static_cast<float>(l.bottomY) + 0.5f, l.client.Width, static_cast<float>(l.bottomY) + 0.5f);

    FillUiRounded(g, l.leftCard1, 12.0f, p.surface, p.border);
    FillUiRounded(g, l.leftCard2, 12.0f, p.surface, p.border);
    FillUiRounded(g, l.leftCard3, 12.0f, p.surface, p.border);
    FillUiRounded(g, l.previewCard, 12.0f, p.surface, p.border);

    DrawBrandLogo(g, RectF(20.0f, 13.0f, 32.0f, 32.0f), p);
    const std::wstring brandTitle = L"VideoCover";
    const std::wstring brandSub = L"视频封面工具";
    const float brandTitleWidth = MeasureUiText(g, brandTitle, 15.5f, FontStyleBold);
    DrawUiText(g, brandTitle, RectF(62.0f, 14.0f, brandTitleWidth + 4.0f, 30.0f),
               15.5f, FontStyleBold, p.text);
    const float subX = 62.0f + brandTitleWidth + 10.0f;
    const float subWidth = MeasureUiText(g, brandSub, 12.0f, FontStyleRegular);
    DrawUiText(g, brandSub, RectF(subX, 15.0f, subWidth + 4.0f, 28.0f), 12.0f, FontStyleRegular, p.secondary);
    const float badgeX = subX + subWidth + 10.0f;
    const RectF badge(badgeX, 18.0f, 64.0f, 22.0f);
    FillUiRounded(g, badge, 11.0f, p.successSoft, WithUiAlpha(p.success, 105));
    DrawUiText(g, L"绿色便携版", RectF(badge.X, badge.Y, badge.Width, badge.Height),
               11.0f, FontStyleBold, p.success, StringAlignmentCenter);

    // Left card headers and inner surfaces.
    DrawUiIcon(g, UiIcon::Folder, l.leftCard1.X + 16.0f, l.leftCard1.Y + 16.0f, 15.0f, p.primary);
    DrawUiText(g, L"选择内容", RectF(l.leftCard1.X + 38.0f, l.leftCard1.Y + 12.0f, 140.0f, 24.0f),
               13.0f, FontStyleBold, p.text);
    const RectF batchBadge(l.leftCard1.GetRight() - 86.0f, l.leftCard1.Y + 13.0f, 70.0f, 22.0f);
    FillUiRounded(g, batchBadge, 11.0f, p.primarySoft, p.primaryBorder);
    DrawUiText(g, L"文件夹批量", RectF(batchBadge.X, batchBadge.Y, batchBadge.Width, batchBadge.Height),
               11.0f, FontStyleBold, p.primary, StringAlignmentCenter);
    FillUiRounded(g, l.pathBox, 8.0f, p.window, p.border);

    DrawUiIcon(g, UiIcon::Clock, l.leftCard2.X + 16.0f, l.leftCard2.Y + 16.0f, 15.0f, p.primary);
    DrawUiText(g, L"截取时间（秒）", RectF(l.leftCard2.X + 38.0f, l.leftCard2.Y + 12.0f, 180.0f, 24.0f),
               13.0f, FontStyleBold, p.text);
    DrawUiText(g, L"支持小数，例如 1.250",
               RectF(l.leftCard2.GetRight() - 178.0f, l.leftCard2.Y + 13.0f, 162.0f, 22.0f),
               11.5f, FontStyleRegular, p.muted, StringAlignmentFar);
    FillUiRounded(g, l.timeInput, 8.0f, p.window, p.border);
    DrawUiText(g, L"秒", RectF(l.timeInput.GetRight() - 32.0f, l.timeInput.Y, 22.0f, l.timeInput.Height),
               12.0f, FontStyleRegular, p.muted, StringAlignmentCenter);

    DrawUiIcon(g, UiIcon::Info, l.leftCard3.X + 16.0f, l.leftCard3.Y + 16.0f, 15.0f, p.primary);
    DrawUiText(g, L"视频信息", RectF(l.leftCard3.X + 38.0f, l.leftCard3.Y + 12.0f, 160.0f, 24.0f),
               13.0f, FontStyleBold, p.text);
    const RectF infoArea(l.leftCard3.X + 16.0f, l.leftCard3.Y + 42.0f,
                         l.leftCard3.Width - 32.0f, l.leftCard3.Height - 56.0f);
    const std::wstring infoText = ReadControlText(gInfo);
    if (gFolderMode) DrawFolderInfo(g, infoArea, infoText, p);
    else DrawSingleInfo(g, infoArea, infoText, p);

    DrawUiIcon(g, UiIcon::Image, l.previewCard.X + 16.0f, l.previewCard.Y + 16.0f, 15.0f, p.primary);
    DrawUiText(g, L"封面预览", RectF(l.previewCard.X + 38.0f, l.previewCard.Y + 12.0f, 180.0f, 24.0f),
               13.0f, FontStyleBold, p.text);

    FillUiRounded(g, l.statusBar, 8.0f, p.window, p.border);
    FillUiCircle(g, l.statusBar.X + 14.0f, l.statusBar.Y + 17.0f, 3.5f, p.success);

    int percent = 0;
    const auto progress = gUiProgressStates.find(gProgress);
    if (progress != gUiProgressStates.end()) {
        const int span = (std::max)(1, progress->second.maximum - progress->second.minimum);
        percent = static_cast<int>(std::lround(100.0f * (progress->second.position - progress->second.minimum) / span));
        percent = (std::max)(0, (std::min)(100, percent));
    }
    DrawUiText(g, std::to_wstring(percent) + L"%", l.percent, 12.0f, FontStyleRegular, p.muted,
               StringAlignmentFar);
}

static void DrawSettingsCardTitle(Graphics& g, const UiPalette& p, UiIcon icon, const std::wstring& title,
                                  float x, float y) {
    DrawUiIcon(g, icon, x, y + 2.0f, 15.0f, p.primary);
    DrawUiText(g, title, RectF(x + 22.0f, y - 2.0f, 360.0f, 24.0f), 13.0f, FontStyleBold, p.text);
}

static void PaintSettingsWindow(HWND h, HDC dc) {
    RECT rc{};
    GetClientRect(h, &rc);
    const float width = static_cast<float>(rc.right);
    const UiPalette p = GetUiPalette();
    Graphics g(dc);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(p.window);

    const RectF header(0, 0, width, 68.0f);
    SolidBrush headerBrush(p.surface);
    g.FillRectangle(&headerBrush, header);
    Pen borderPen(p.border, 1.0f);
    g.DrawLine(&borderPen, 0.0f, 67.5f, width, 67.5f);

    const RectF iconBadge(20.0f, 17.0f, 34.0f, 34.0f);
    FillUiRounded(g, iconBadge, 9.0f, p.primarySoft, p.primaryBorder);
    DrawUiIcon(g, UiIcon::Gear, 28.0f, 25.0f, 18.0f, p.primary);
    DrawUiText(g, L"VideoCover 设置", RectF(64.0f, 12.0f, 360.0f, 24.0f), 15.0f, FontStyleBold, p.text);
    DrawUiText(g, L"封面缓存管理与资源管理器封面刷新", RectF(64.0f, 35.0f, 380.0f, 20.0f),
               12.0f, FontStyleRegular, p.muted);

    const RectF card1(20.0f, 82.0f, width - 40.0f, 126.0f);
    FillUiRounded(g, card1, 12.0f, p.surface, p.border);
    DrawSettingsCardTitle(g, p, UiIcon::Folder, L"当前封面缓存目录", 36.0f, 96.0f);
    const RectF rememberTag(card1.GetRight() - 118.0f, 95.0f, 102.0f, 22.0f);
    FillUiRounded(g, rememberTag, 11.0f, p.primarySoft, p.primaryBorder);
    DrawUiText(g, L"首次启动自动记住", RectF(rememberTag.X, rememberTag.Y, rememberTag.Width, rememberTag.Height),
               11.0f, FontStyleBold, p.primary, StringAlignmentCenter);

    const RectF pathBox(36.0f, 128.0f, width - 72.0f, 64.0f);
    FillUiRounded(g, pathBox, 10.0f, p.window, p.border);
    const RectF folderBadge(48.0f, 144.0f, 32.0f, 32.0f);
    FillUiRounded(g, folderBadge, 8.0f, p.primarySoft);
    DrawUiIcon(g, UiIcon::Folder, 56.0f, 152.0f, 16.0f, p.primary);
    DrawUiText(g, L"当前生效缓存路径", RectF(90.0f, 136.0f, 220.0f, 17.0f), 11.0f, FontStyleRegular, p.muted);
    const std::wstring cachePath = vc_cache::CacheDirectory().wstring();
    DrawUiText(g, cachePath, RectF(90.0f, 154.0f, 224.0f, 24.0f), 13.0f, FontStyleBold, p.text);

    const RectF statusPill(330.0f, 145.0f, 78.0f, 30.0f);
    FillUiRounded(g, statusPill, 6.0f, p.successSoft, WithUiAlpha(p.success, 95));
    FillUiCircle(g, statusPill.X + 12.0f, statusPill.Y + 15.0f, 3.0f, p.success);
    DrawUiText(g, L"正常读写", RectF(statusPill.X + 20.0f, statusPill.Y, 52.0f, statusPill.Height),
               11.5f, FontStyleRegular, p.success);

    const RectF card2(20.0f, 220.0f, width - 40.0f, 184.0f);
    FillUiRounded(g, card2, 12.0f, p.surface, p.border);
    DrawSettingsCardTitle(g, p, UiIcon::Refresh, L"缓存清理与封面刷新", 36.0f, 234.0f);

    const RectF row1(36.0f, 258.0f, width - 72.0f, 54.0f);
    FillUiRounded(g, row1, 10.0f, p.window, p.border);
    DrawUiText(g, L"清除全部缓存", RectF(52.0f, 266.0f, 260.0f, 20.0f), 13.0f, FontStyleBold, p.text);
    DrawUiText(g, L"清理仅影响本软件缓存，并定向刷新对应视频。", RectF(52.0f, 285.0f, 370.0f, 18.0f),
               11.5f, FontStyleRegular, p.muted);

    const RectF row2(36.0f, 322.0f, width - 72.0f, 54.0f);
    FillUiRounded(g, row2, 10.0f, p.window, p.border);
    DrawUiText(g, L"扫描文件夹并刷新视频封面", RectF(52.0f, 330.0f, 350.0f, 20.0f), 13.0f, FontStyleBold, p.text);
    DrawUiText(g, L"逐个检查所选文件夹内的视频，并强制刷新其资源管理器封面。",
               RectF(52.0f, 349.0f, 360.0f, 18.0f), 11.5f, FontStyleRegular, p.muted);

}

static void LayoutSettingsControls(HWND h, int width, int height) {
    (void)height;
    (void)width;
    MoveWindowToRect(gSettingsCloseBtn, RectF(548.0f, 18.0f, 32.0f, 32.0f));
    MoveWindowToRect(GetDlgItem(h, ID_SETTINGS_MIGRATE), RectF(420.0f, 143.0f, 132.0f, 34.0f));
    MoveWindowToRect(GetDlgItem(h, ID_SETTINGS_CLEAR), RectF(448.0f, 269.0f, 100.0f, 32.0f));
    MoveWindowToRect(gScanButton, RectF(424.0f, 333.0f, 124.0f, 32.0f));
    MoveWindowToRect(GetDlgItem(h, ID_SETTINGS_UNINSTALL), RectF(424.0f, 448.0f, 156.0f, 34.0f));
    MoveWindowToRect(gScanStatus, RectF(36.0f, 409.0f, 528.0f, 20.0f));
    MoveWindowToRect(gScanProgress, RectF(36.0f, 431.0f, 528.0f, 8.0f));
}
std::wstring ReadTimeText(){ wchar_t t[128]{}; GetWindowTextW(gTime,t,128); return t[0]?t:L"0"; }
bool ValidTime(const std::wstring& stamp){ try{ size_t used=0; double v=std::stod(stamp,&used); return used==stamp.size() && v>=0 && std::isfinite(v); }catch(...){ return false; } }
void PumpMessages(){ MSG msg; while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){ TranslateMessage(&msg); DispatchMessageW(&msg); } }
bool ProbeDurationSeconds(const fs::path& file,double& seconds,std::wstring& diagnostic){
    std::wstring output=RunTool(FindTool(L"ffprobe.exe"),{
        L"-v",L"error",L"-show_entries",L"format=duration",
        L"-of",L"default=noprint_wrappers=1:nokey=1",file.wstring()
    });
    diagnostic=gLastOutput;
    if(gLastExitCode!=0 || output.empty()) return false;
    std::wistringstream lines(output); std::wstring line;
    while(std::getline(lines,line)){
        while(!line.empty() && iswspace(line.front())) line.erase(line.begin());
        while(!line.empty() && iswspace(line.back())) line.pop_back();
        if(line.empty()) continue;
        try{
            size_t used=0; double value=std::stod(line,&used);
            if(used==line.size() && std::isfinite(value) && value>0){ seconds=value; return true; }
        }catch(...){}
    }
    return false;
}
void BatchGenerate(){
    if(!gFolderMode || gFolder.empty()) return;
    std::wstring stamp=ReadTimeText();
    if(!ValidTime(stamp)){ SetStatus(L"截取时间格式不正确，请输入非负秒数，例如 5.250"); return; }
    double requestedSeconds=0;
    try { requestedSeconds=std::stod(stamp); } catch(...) { SetStatus(L"截取时间格式不正确"); return; }
    if(MessageBoxW(gMain,L"将处理所选文件夹及其全部子文件夹中的视频，统一使用当前截取时间。\n\n只有成功生成新封面后才会替换旧封面；超出视频时长的文件会跳过，原有封面不会被覆盖。是否继续？",L"确认批量生成",MB_ICONQUESTION|MB_YESNO)!=IDYES) return;

    GenerationUiLock generationUiLock;
    std::vector<fs::path> files;
    std::error_code ec;
    SetStatus(L"正在扫描视频文件…"); SendMessageW(gProgress,PBM_SETPOS,0,0); PumpMessages();
    for(fs::recursive_directory_iterator it(gFolder,fs::directory_options::skip_permission_denied,ec),end;it!=end;it.increment(ec)){
        if(ec){ ec.clear(); continue; }
        if(!it->is_regular_file(ec)){ ec.clear(); continue; }
        if(IsVideo(it->path())) files.push_back(it->path());
    }
    const size_t total=files.size();
    gFolderVideoCount = total;
    if(total==0){ EnableWindow(gBatchBtn, FALSE); SetStatus(L"所选文件夹及其子文件夹中没有找到支持的视频文件"); return; }
    SendMessageW(gProgress,PBM_SETRANGE32,0,(LPARAM)total); SendMessageW(gProgress,PBM_SETPOS,0,0);
    EnableWindow(gBatchBtn,FALSE); EnableWindow(gPreviewBtn,FALSE); EnableWindow(gSaveBtn,FALSE);
    size_t ok=0,failed=0,skipped=0; std::wstring failures,skipDetails; std::wstring ffmpeg=FindTool(L"ffmpeg.exe");
    for(size_t i=0;i<total;++i){
        const fs::path& file=files[i];
        SetStatus(L"正在检查 "+std::to_wstring(i+1)+L" / "+std::to_wstring(total)+L"："+file.filename().wstring());
        SendMessageW(gProgress,PBM_SETPOS,(WPARAM)i,0); PumpMessages();

        double duration=0; std::wstring probeDiagnostic;
        if(!ProbeDurationSeconds(file,duration,probeDiagnostic)){
            ++failed;
            if(failures.size()<16000) failures+=L"文件："+file.wstring()+L"\r\n原因：无法读取视频时长，无法判断截取时间是否有效。\r\nffprobe：\r\n"+(probeDiagnostic.empty()?L"无错误输出":probeDiagnostic)+L"\r\n--------------------\r\n";
            SendMessageW(gProgress,PBM_SETPOS,(WPARAM)(i+1),0); PumpMessages();
            continue;
        }
        if(requestedSeconds>=duration){
            ++skipped;
            wchar_t dur[64]{}; swprintf_s(dur,L"%.3f",duration);
            if(skipDetails.size()<16000) skipDetails+=L"文件："+file.wstring()+L"\r\n设置时间："+stamp+L" 秒\r\n视频时长："+dur+L" 秒\r\n原因：截取时间达到或超出视频时长，已跳过，未覆盖原有封面。\r\n--------------------\r\n";
            SendMessageW(gProgress,PBM_SETPOS,(WPARAM)(i+1),0); PumpMessages();
            continue;
        }

        SetStatus(L"正在生成 "+std::to_wstring(i+1)+L" / "+std::to_wstring(total)+L"："+file.filename().wstring());
        PumpMessages();
        fs::path dest=vc_cache::CoverPathForVideo(file);
        std::error_code check;
        bool encoded=false;
        DWORD moveError=0;
        fs::path rawTemp, compressedTemp;
        if (!dest.empty()) {
            fs::create_directories(dest.parent_path(), check);
            if (!check) {
                const std::wstring suffix=L"_"+std::to_wstring(GetCurrentProcessId())+L"_"+std::to_wstring(i);
                rawTemp=dest.parent_path()/(dest.stem().wstring()+L"_raw"+suffix+L".jpg");
                compressedTemp=dest.parent_path()/(dest.stem().wstring()+L"_new"+suffix+L".jpg");
                fs::remove(rawTemp,check); check.clear(); fs::remove(compressedTemp,check); check.clear();
                RunTool(ffmpeg,{L"-hide_banner",L"-loglevel",L"error",L"-y",L"-ss",stamp,L"-i",file.wstring(),L"-vf",L"scale=trunc(iw/2)*2:trunc(ih/2)*2,format=yuvj420p",L"-c:v",L"mjpeg",L"-threads:v",L"1",L"-pix_fmt",L"yuvj420p",L"-strict",L"unofficial",L"-frames:v",L"1",L"-q:v",L"2",rawTemp.wstring()});
                bool rawExists=fs::exists(rawTemp,check)&&!check; auto rawBytes=rawExists?fs::file_size(rawTemp,check):0;
                encoded=(gLastExitCode==0 && rawExists && !check && rawBytes>0 && SaveCompressedJpeg(rawTemp.wstring(),compressedTemp));
                if (!encoded && gLastExitCode==0) { gLastExitCode=ERROR_INVALID_DATA; gLastOutput=L"封面压缩或缓存图片生成失败。"; }
                if (encoded) {
                    if (!vc_cache::RecordSourceVideo(compressedTemp, file)) {
                        gLastExitCode = ERROR_WRITE_FAULT;
                        gLastOutput = L"无法将来源信息写入 JPG 元数据；为保证缓存可安全迁移和清理，已保留原封面。";
                        encoded = false;
                    } else if (!MoveFileExW(compressedTemp.c_str(),dest.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
                        moveError=GetLastError(); encoded=false;
                    }
                }
            }
        }
        if (!rawTemp.empty()) fs::remove(rawTemp,check);
        if (!compressedTemp.empty()) fs::remove(compressedTemp,check);
        if (encoded) { ++ok; NotifyVideoThumbnailChanged(file.wstring()); }
        else {
            ++failed;
            if(failures.size()<16000){
                wchar_t ecbuf[64]{}; swprintf_s(ecbuf,L"%lu (0x%08lX)",(unsigned long)(moveError?moveError:gLastExitCode),(unsigned long)(moveError?moveError:gLastExitCode));
                failures+=L"文件："+file.wstring()+L"\r\n时间："+stamp+L" 秒\r\n缓存目标："+(dest.empty()?L"无法确定缓存目录":dest.wstring())+L"\r\n退出码："+ecbuf+L"\r\n"+(gLastOutput.empty()?L"封面缓存生成失败，请检查 LOCALAPPDATA 目录权限或 FFmpeg 输出。":gLastOutput)+L"\r\n--------------------\r\n";
            }
        }
        SendMessageW(gProgress,PBM_SETPOS,(WPARAM)(i+1),0); PumpMessages();
    }
    EnableWindow(gBatchBtn, gFolderMode && gFolderVideoCount > 0 ? TRUE : FALSE);
    gErrorDetails=L"VideoCover 文件夹批量生成结果\r\n文件夹："+gFolder+L"\r\n统一截取时间："+stamp+L" 秒\r\n扫描视频："+std::to_wstring(total)+L"\r\n成功生成封面："+std::to_wstring(ok)+L"\r\n失败："+std::to_wstring(failed)+L"\r\n跳过（截取时间达到或超出视频时长）："+std::to_wstring(skipped)+L"\r\n\r\n"+
        (skipDetails.empty()?L"":L"跳过详情：\r\n"+skipDetails)+
        (failures.empty()?L"":L"失败详情：\r\n"+failures)+
        ((skipDetails.empty()&&failures.empty())?L"全部视频均成功生成封面。":L"");
    if(failed||skipped){ ShowCopyError(gErrorDetails); SetWindowTextW(gCopyBtn,L"复制结果"); SetStatus(L"批量处理完成：成功 "+std::to_wstring(ok)+L"，失败 "+std::to_wstring(failed)+L"，跳过 "+std::to_wstring(skipped)+L"。可复制处理报告。"); }
    else { HideCopyError(); SetStatus(L"批量处理完成：扫描 "+std::to_wstring(total)+L" 个视频，成功生成 "+std::to_wstring(ok)+L" 张封面。"); }
}

// ---------------- Cache settings window ----------------
struct ManagedCacheEntry { fs::path cover; fs::path sourceVideo; };

static std::vector<ManagedCacheEntry> FindManagedCacheEntries(const fs::path& directory, bool& scanFailed) {
    std::vector<ManagedCacheEntry> entries;
    scanFailed = false;
    std::error_code ec;
    if (!fs::exists(directory, ec)) { scanFailed = static_cast<bool>(ec); return entries; }
    for (fs::directory_iterator it(directory, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code itemError;
        if (!it->is_regular_file(itemError) || itemError) continue;
        const fs::path cover = it->path();
        if (_wcsicmp(cover.extension().c_str(), L".jpg") != 0 || !vc_cache::IsManagedCoverFile(cover)) continue;
        fs::path source;
        if (!vc_cache::ReadSourceVideo(cover, source)) continue;
        entries.push_back({cover, source});
    }
    scanFailed = static_cast<bool>(ec);
    return entries;
}

static bool FilesAreIdentical(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const auto sizeA = fs::file_size(a, ec); if (ec) return false;
    const auto sizeB = fs::file_size(b, ec); if (ec || sizeA != sizeB) return false;
    HANDLE ha = CreateFileW(a.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (ha == INVALID_HANDLE_VALUE) return false;
    HANDLE hb = CreateFileW(b.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hb == INVALID_HANDLE_VALUE) { CloseHandle(ha); return false; }
    BYTE ba[64 * 1024], bb[64 * 1024];
    bool same = true;
    for (;;) {
        DWORD ra = 0, rb = 0;
        if (!ReadFile(ha, ba, sizeof(ba), &ra, nullptr) || !ReadFile(hb, bb, sizeof(bb), &rb, nullptr)) { same = false; break; }
        if (ra != rb || (ra && memcmp(ba, bb, ra) != 0)) { same = false; break; }
        if (!ra) break;
    }
    CloseHandle(hb); CloseHandle(ha);
    return same;
}

static bool CopyFileWithoutOverwritingUnrelated(const fs::path& source, const fs::path& target) {
    std::error_code ec;
    if (fs::exists(target, ec)) {
        if (ec || !FilesAreIdentical(source, target)) return false;
        DWORD attrs = GetFileAttributesW(target.c_str());
        return attrs != INVALID_FILE_ATTRIBUTES && SetFileAttributesW(target.c_str(), attrs | FILE_ATTRIBUTE_HIDDEN);
    }
    if (ec) return false;
    if (!fs::copy_file(source, target, fs::copy_options::none, ec) || ec) return false;
    DWORD attrs = GetFileAttributesW(target.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !SetFileAttributesW(target.c_str(), attrs | FILE_ATTRIBUTE_HIDDEN)) return false;
    return true;
}

static fs::path NormalizeDirectoryPath(const fs::path& value, std::error_code& ec) {
    fs::path absolute = fs::absolute(value, ec).lexically_normal();
    if (ec) return {};
    std::wstring text = absolute.wstring();
    const size_t rootLength = absolute.root_path().wstring().size();
    while (text.size() > rootLength && !text.empty() && (text.back() == L'\\' || text.back() == L'/')) text.pop_back();
    return fs::path(text);
}

static bool IsPathWithin(const fs::path& child, const fs::path& parent) {
    std::error_code ec;
    const fs::path childPath = NormalizeDirectoryPath(child, ec); if (ec) return false;
    const fs::path parentPath = NormalizeDirectoryPath(parent, ec); if (ec) return false;
    const std::wstring c = childPath.wstring(), p = parentPath.wstring();
    if (c.size() < p.size()) return false;
    if (_wcsnicmp(c.c_str(), p.c_str(), p.size()) != 0) return false;
    if (c.size() == p.size()) return true;
    if (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) return true;
    return c[p.size()] == L'\\' || c[p.size()] == L'/';
}

static bool SameDirectoryPath(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    const fs::path pa = NormalizeDirectoryPath(a, ec); if (ec) return false;
    const fs::path pb = NormalizeDirectoryPath(b, ec); if (ec) return false;
    return _wcsicmp(pa.c_str(), pb.c_str()) == 0;
}

static bool MigrateCache(const fs::path& oldDir, const fs::path& newDir, std::wstring& message) {
    std::error_code ec;
    if (oldDir.empty() || newDir.empty()) { message = L"缓存目录路径无效。"; return false; }
    fs::path oldAbs = NormalizeDirectoryPath(oldDir, ec); if (ec) { message = L"无法解析原缓存目录。"; return false; }
    fs::path newAbs = NormalizeDirectoryPath(newDir, ec); if (ec) { message = L"无法解析新缓存目录。"; return false; }
    if (_wcsicmp(oldAbs.c_str(), newAbs.c_str()) == 0) {
        fs::create_directories(newAbs, ec);
        if (ec) { message = L"无法创建缓存目录：" + newAbs.wstring(); return false; }
        message = L"新旧缓存位置相同，无需迁移。"; return true;
    }
    if (IsPathWithin(newAbs, oldAbs) || IsPathWithin(oldAbs, newAbs)) {
        message = L"新旧缓存目录不能相互嵌套，请选择两个独立文件夹。"; return false;
    }
    fs::create_directories(newAbs, ec);
    if (ec) { message = L"无法创建新缓存目录：" + newAbs.wstring(); return false; }
    const bool oldExists = fs::exists(oldAbs, ec);
    if (ec) { message = L"无法访问原缓存目录。"; return false; }
    if (!oldExists) { message = L"原缓存目录尚不存在，无需迁移。"; return true; }
    bool scanFailed = false;
    const auto entries = FindManagedCacheEntries(oldAbs, scanFailed);
    if (scanFailed) { message = L"读取原缓存目录失败，迁移未完成；原缓存保持不变。"; return false; }
    size_t copiedEntries = 0;
    for (const auto& entry : entries) {
        const fs::path newCover = newAbs / entry.cover.filename();
        if (!CopyFileWithoutOverwritingUnrelated(entry.cover, newCover)) {
            message = L"迁移缓存失败：" + entry.cover.filename().wstring() +
                      L"\r\n新目录存在同名但内容不同的文件，或当前目录不可写。\r\n原缓存未删除，设置未切换。";
            return false;
        }
        if (!vc_cache::IsManagedCoverFile(newCover)) {
            message = L"迁移后的封面校验失败：" + entry.cover.filename().wstring() +
                      L"\r\n原缓存未删除，设置未切换。";
            return false;
        }
        ++copiedEntries;
    }
    message = L"已迁移并校验 " + std::to_wstring(copiedEntries) + L" 张单文件封面缓存。";
    return true;
}

static bool RefreshOldCacheAfterSwitch(const fs::path& oldDir, const fs::path& newDir) {
    if (SameDirectoryPath(oldDir, newDir)) return true;
    bool scanFailed = false;
    const auto entries = FindManagedCacheEntries(oldDir, scanFailed);
    for (const auto& entry : entries) NotifyVideoThumbnailRemoved(entry.sourceVideo.wstring());
    return !scanFailed;
}

// Delete only JPGs positively identified as VideoCover cache entries.
// Unrelated files and the old directory itself are always preserved.
static size_t DeleteManagedCacheFiles(const fs::path& oldDir, bool& scanFailed, size_t& deleteFailed) {
    scanFailed = false;
    deleteFailed = 0;
    std::error_code ec;
    if (!fs::exists(oldDir, ec)) { scanFailed = static_cast<bool>(ec); return 0; }
    const auto entries = FindManagedCacheEntries(oldDir, scanFailed);
    if (scanFailed) return 0;
    size_t removed = 0;
    for (const auto& entry : entries) {
        DWORD attrs = GetFileAttributesW(entry.cover.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))) {
            if (!SetFileAttributesW(entry.cover.c_str(), FILE_ATTRIBUTE_NORMAL)) { ++deleteFailed; continue; }
        }
        std::error_code removeError;
        if (fs::remove(entry.cover, removeError) && !removeError) ++removed;
        else ++deleteFailed;
    }
    return removed;
}

static int CALLBACK CacheFolderPickerCallback(HWND dialog, UINT message, LPARAM, LPARAM data);

static void MigrateAndSaveCache() {
    if (gScanRunning.load()) return;

    const fs::path oldDir = vc_cache::CacheDirectory();
    const std::wstring initialPath = oldDir.wstring();
    BROWSEINFOW bi{};
    bi.hwndOwner = gSettingsWindow;
    bi.lpszTitle = L"选择新的封面缓存文件夹。迁移并校验成功、切换生效后，将自动删除旧目录中 VideoCover 生成的封面缓存。";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
    bi.lpfn = CacheFolderPickerCallback;
    bi.lParam = reinterpret_cast<LPARAM>(initialPath.c_str());
    LPITEMIDLIST id = SHBrowseForFolderW(&bi);
    if (!id) return;

    wchar_t selected[32768]{};
    const bool gotPath = SHGetPathFromIDListW(id, selected) != FALSE;
    CoTaskMemFree(id);
    if (!gotPath || !selected[0]) {
        MessageBoxW(gSettingsWindow, L"无法读取所选文件夹，缓存位置未更改。", L"迁移缓存", MB_OK | MB_ICONERROR);
        return;
    }

    std::error_code ec;
    const fs::path newDir(selected);
    fs::create_directories(newDir, ec);
    if (ec || !fs::is_directory(newDir, ec) || ec) {
        MessageBoxW(gSettingsWindow, L"无法创建或访问所选文件夹，请检查路径和权限。原缓存位置未更改。", L"迁移缓存", MB_OK | MB_ICONERROR);
        return;
    }

    std::wstring report;
    if (!MigrateCache(oldDir, newDir, report)) {
        MessageBoxW(gSettingsWindow, report.c_str(), L"迁移缓存失败", MB_OK | MB_ICONWARNING);
        return;
    }

    if (!SameDirectoryPath(oldDir, newDir) && !vc_cache::SetCacheDirectory(newDir)) {
        // Migration only copies files. If saving the new path fails, the active
        // registry setting remains the old path and the original cache is intact.
        MessageBoxW(gSettingsWindow,
            L"缓存文件已复制并校验，但无法保存新的缓存位置。软件仍使用原缓存目录；原缓存未删除。请检查当前用户注册表权限后重试。",
            L"保存缓存位置失败", MB_OK | MB_ICONERROR);
        return;
    }

    bool refreshOk = true;
    size_t deletedOld = 0, deleteFailed = 0;
    bool deleteScanFailed = false;
    if (!SameDirectoryPath(oldDir, newDir)) {
        refreshOk = RefreshOldCacheAfterSwitch(oldDir, newDir);
        // The new location is now active and all managed files were copied and
        // verified. Only now remove old VideoCover-owned JPGs.
        deletedOld = DeleteManagedCacheFiles(oldDir, deleteScanFailed, deleteFailed);
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    }

    if (!refreshOk) {
        report += L"\r\n\r\n新缓存位置已保存。部分视频的资源管理器缩略图未能自动刷新，可重新打开对应文件夹。";
    }
    report += L"\r\n\r\n已删除旧目录中的 VideoCover 封面缓存：" + std::to_wstring(deletedOld) + L" 个文件。";
    if (deleteScanFailed || deleteFailed) {
        report += L"\r\n仍有 " + std::to_wstring(deleteFailed + (deleteScanFailed ? 1 : 0)) + L" 项未能删除，请检查旧目录权限后手动清理。";
    }
    report += L"\r\n旧目录中的其他文件不会被删除。";
    if (gMain) SetStatus(L"缓存迁移完成，当前使用新缓存目录。");
    MessageBoxW(gSettingsWindow, report.c_str(), L"迁移并保存缓存完成", MB_OK | (refreshOk ? MB_ICONINFORMATION : MB_ICONWARNING));
    if (gSettingsWindow) DestroyWindow(gSettingsWindow);
}

static void RefreshMissingCoverFolder() {
    if (gScanRunning.load()) return;
    BROWSEINFOW bi{};
    bi.hwndOwner = gSettingsWindow;
    bi.lpszTitle = L"选择需要检查并刷新缩略图的视频文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST id = SHBrowseForFolderW(&bi);
    if (!id) return;

    wchar_t selected[MAX_PATH]{};
    const bool gotPath = SHGetPathFromIDListW(id, selected) != FALSE;
    CoTaskMemFree(id);
    if (!gotPath || !selected[0]) return;

    const fs::path root(selected);
    std::error_code ec;
    if (!fs::exists(root, ec) || ec || !fs::is_directory(root, ec) || ec) {
        MessageBoxW(gSettingsWindow, L"无法访问所选文件夹。", L"刷新缩略图", MB_OK | MB_ICONERROR);
        return;
    }

    gScanRunning.store(true);
    SetScanUiLocked(true);
    if (gScanButton) EnableWindow(gScanButton, FALSE);
    if (gScanProgress) {
        ShowWindow(gScanProgress, SW_SHOW);
        SendMessageW(gScanProgress, PBM_SETMARQUEE, TRUE, 35);
    }
    if (gScanStatus) {
        SetWindowTextW(gScanStatus, L"正在扫描磁盘并检查封面，请稍候……");
        ShowWindow(gScanStatus, SW_SHOW);
    }
    if (gSettingsWindow) InvalidateRect(gSettingsWindow, nullptr, FALSE);
    if (gMain) SetStatus(L"正在扫描所选目录；扫描期间软件仍可响应，请勿关闭窗口。");
    const HWND target = gSettingsWindow;

    std::thread([root, target]() {
        auto result = std::make_unique<ScanResult>();
        std::error_code iterError;
        fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, iterError), end;
        while (it != end) {
            if (iterError) {
                result->failed = true;
                iterError.clear();
                it.increment(iterError);
                continue;
            }
            std::error_code itemError;
            if (it->is_regular_file(itemError) && !itemError && IsVideo(it->path())) {
                ++result->scanned;
                const fs::path expectedCover = vc_cache::CoverPathForVideo(it->path());
                bool hasValidCover = false;
                itemError.clear();
                if (!expectedCover.empty() && fs::exists(expectedCover, itemError) && !itemError)
                    hasValidCover = IsManagedCoverForVideo(expectedCover, it->path());

                if (hasValidCover) {
                    // Re-read the exact existing cache for this video. This also
                    // handles a first launch where the user selected an older cache folder.
                    NotifyVideoThumbnailChanged(it->path().wstring());
                    ++result->refreshed;
                } else {
                    // If there is no matching custom JPG, discard a stale custom
                    // thumbnail and let Explorer fall back to its native provider.
                    NotifyVideoThumbnailRemoved(it->path().wstring());
                    ++result->nativeFallback;
                }
                if ((result->scanned % 25) == 0)
                    PostMessageW(target, WM_VC_SCAN_PROGRESS, (WPARAM)result->scanned, (LPARAM)result->refreshed);
            } else if (itemError) {
                result->failed = true;
            }
            iterError.clear();
            it.increment(iterError);
        }
        if (iterError) result->failed = true;
        PostMessageW(target, WM_VC_SCAN_DONE, 0, (LPARAM)result.release());
    }).detach();
}

static void UninstallFromSettings() {
    const int choice = MessageBoxW(gSettingsWindow,
        L"请选择卸载方式：\r\n\r\n“是”：正常卸载，移除缩略图组件并恢复视频原有缩略图，保留封面缓存备份。\r\n\r\n“否”：完全卸载，移除缩略图组件、恢复视频原有缩略图，并删除经过验证的 VideoCover 专属封面缓存。\r\n\r\n两种方式都会自动删除本软件程序文件夹。原视频文件和其他图片不会被删除。",
        L"卸载 VideoCover", MB_YESNOCANCEL | MB_ICONWARNING | MB_DEFBUTTON1);
    if (choice == IDCANCEL) return;
    const bool normalMode = choice == IDYES;
    const wchar_t* mode = normalMode ? L"normal" : L"complete";
    if (gScanRunning.load()) {
        MessageBoxW(gSettingsWindow, L"磁盘扫描尚未结束，请完成扫描后再卸载。", L"无法卸载", MB_OK | MB_ICONINFORMATION);
        return;
    }
    const fs::path script = fs::path(ExeDir()) / L"uninstall.bat";
    if (!fs::exists(script)) {
        MessageBoxW(gSettingsWindow, L"找不到 uninstall.bat，请确认没有单独移动或删除卸载脚本。", L"卸载失败", MB_OK | MB_ICONERROR);
        return;
    }
    if (gSettingsWindow) EnableWindow(gSettingsWindow, FALSE);
    // Invalidate every known custom-cover video while the provider can still
    // delegate to the original handler. This restores native thumbnails for
    // both uninstall modes; normal uninstall merely keeps the unused JPG files.
    bool cacheScanFailed = false;
    const auto managedCovers = FindManagedCacheEntries(vc_cache::CacheDirectory(), cacheScanFailed);
    // Hide the custom JPGs temporarily so forced extraction falls through to
    // the original Windows/third-party thumbnail handler. Normal uninstall
    // restores these inert backups; complete uninstall deletes them.
    std::vector<std::pair<fs::path, fs::path>> heldCovers;
    for (const auto& entry : managedCovers) {
        fs::path held = entry.cover;
        held += L".vc-uninstall-hold";
        std::error_code moveError;
        fs::rename(entry.cover, held, moveError);
        if (!moveError) {
            heldCovers.emplace_back(entry.cover, held);
            NotifyVideoThumbnailRemoved(entry.sourceVideo.wstring());
        }
    }
    if (cacheScanFailed || heldCovers.size() != managedCovers.size()) {
        for (const auto& held : heldCovers) {
            std::error_code restoreError;
            fs::rename(held.second, held.first, restoreError);
        }
        if (gSettingsWindow) EnableWindow(gSettingsWindow, TRUE);
        MessageBoxW(gSettingsWindow, L"无法完整检查或暂存封面缓存，已取消卸载，避免部分视频无法恢复原有缩略图。请检查缓存目录权限后重试。", L"卸载已取消", MB_OK | MB_ICONWARNING);
        return;
    }
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    SetStatus(L"正在恢复原有缩略图并卸载 VideoCover，请稍候……");
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = script.c_str();
    sei.lpParameters = mode;
    const std::wstring workingDirectory = ExeDir();
    sei.lpDirectory = workingDirectory.c_str();
    sei.nShow = SW_HIDE;
    gLastExitCode = ERROR_GEN_FAILURE;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, INFINITE);
        GetExitCodeProcess(sei.hProcess, &gLastExitCode);
        CloseHandle(sei.hProcess);
    } else {
        gLastExitCode = GetLastError();
    }
    if (gLastExitCode == 0) {
        for (const auto& held : heldCovers) {
            std::error_code cleanupError;
            if (normalMode) fs::rename(held.second, held.first, cleanupError);
            else fs::remove(held.second, cleanupError);
        }
        MessageBoxW(gMain, normalMode
            ? L"VideoCover 已正常卸载。视频原有缩略图已请求恢复，封面缓存备份已保留。程序文件夹将在软件退出后自动删除。"
            : L"VideoCover 已完全卸载。视频原有缩略图已请求恢复，经过验证的专属封面缓存已清理。程序文件夹将在软件退出后自动删除。",
            L"卸载完成", MB_OK | MB_ICONINFORMATION);
        if (gSettingsWindow) DestroyWindow(gSettingsWindow);
        PostMessageW(gMain, WM_CLOSE, 0, 0);
    } else {
        for (const auto& held : heldCovers) {
            std::error_code restoreError;
            if (fs::exists(held.second, restoreError) && !restoreError)
                fs::rename(held.second, held.first, restoreError);
        }
        if (gSettingsWindow) EnableWindow(gSettingsWindow, TRUE);
        std::wstring msg = L"卸载未能完整完成，程序窗口仍保持打开。\r\n错误码：" + std::to_wstring(gLastExitCode);
        if (!gLastOutput.empty()) msg += L"\r\n\r\n" + gLastOutput;
        MessageBoxW(gSettingsWindow, msg.c_str(), L"卸载失败", MB_OK | MB_ICONERROR);
    }
}

static void ClearAppCache() {
    if (MessageBoxW(gSettingsWindow,
        L"确定清除 VideoCover 当前缓存目录中的全部封面缓存吗？\r\n\r\n只删除能够通过 JPG 内嵌来源路径和文件名校验的 VideoCover 封面。不会清理 Windows 全局缩略图数据库，也不会删除目录中的其他图片或文件。",
        L"确认清除缓存", MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;

    const fs::path dir = vc_cache::CacheDirectory();
    bool scanFailed = false;
    const auto entries = FindManagedCacheEntries(dir, scanFailed);
    size_t removed = 0, notified = 0;
    bool failed = scanFailed;
    std::vector<fs::path> affectedVideos;
    for (const auto& entry : entries) {
        std::error_code removeError;
        if (fs::remove(entry.cover, removeError)) { ++removed; affectedVideos.push_back(entry.sourceVideo); }
        if (removeError) failed = true;
    }

    std::sort(affectedVideos.begin(), affectedVideos.end(), [](const fs::path& a, const fs::path& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    affectedVideos.erase(std::unique(affectedVideos.begin(), affectedVideos.end(), [](const fs::path& a, const fs::path& b) {
        return _wcsicmp(a.c_str(), b.c_str()) == 0;
    }), affectedVideos.end());
    for (const auto& video : affectedVideos) {
        NotifyVideoThumbnailRemoved(video.wstring());
        ++notified;
    }

    std::wstring msg = L"已删除 " + std::to_wstring(removed) + L" 个通过校验的 VideoCover 单文件封面缓存。\r\n已定向通知资源管理器刷新 " + std::to_wstring(notified) + L" 个对应视频。\r\n没有内嵌来源信息或校验不通过的文件会保留，不会仅凭文件名删除。";
    if (failed) msg += L"\r\n\r\n部分文件无法读取或删除，请检查文件占用、目录权限后重试。";
    MessageBoxW(gSettingsWindow, msg.c_str(), L"清除缓存结果", MB_OK | (failed ? MB_ICONWARNING : MB_ICONINFORMATION));
    if (failed) {
        if (gMain) SetStatus(L"缓存清理未全部完成，请检查占用文件或权限后重试。");
        return;
    }
    if (gMain) SetStatus(L"VideoCover 自身缓存已清理；仅刷新了 JPG 内嵌来源路径对应的视频。");
    if (gSettingsWindow) DestroyWindow(gSettingsWindow);
}

LRESULT CALLBACK SettingsProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        gSettingsCloseBtn = CreateOwnerButton(h, L"", ID_SETTINGS_CLOSE, RectF(548.0f, 18.0f, 32.0f, 32.0f));
        CreateOwnerButton(h, L"迁移并保存缓存…", ID_SETTINGS_MIGRATE, RectF(420.0f, 143.0f, 132.0f, 34.0f));
        CreateOwnerButton(h, L"清除全部缓存", ID_SETTINGS_CLEAR, RectF(448.0f, 269.0f, 100.0f, 32.0f));
        gScanButton = CreateOwnerButton(h, L"扫描并刷新封面", ID_SETTINGS_REFRESH_MISSING, RectF(424.0f, 333.0f, 124.0f, 32.0f));
        CreateOwnerButton(h, L"卸载 VideoCover…", ID_SETTINGS_UNINSTALL, RectF(424.0f, 448.0f, 156.0f, 34.0f));

        gScanStatus = CreateWindowW(L"STATIC", L"", WS_CHILD, 36, 409, 528, 20, h, nullptr,
                                    GetModuleHandleW(nullptr), nullptr);
        if (gScanStatus && gStatusFont) SendMessageW(gScanStatus, WM_SETFONT, reinterpret_cast<WPARAM>(gStatusFont), TRUE);
        gScanProgress = CreateWindowW(PROGRESS_CLASSW, L"", WS_CHILD | PBS_MARQUEE, 36, 431, 528, 8, h,
                                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(207)), GetModuleHandleW(nullptr), nullptr);
        InstallModernProgress(gScanProgress);
        LayoutSettingsControls(h, 600, 500);
        if (HRGN region = CreateRoundRectRgn(0, 0, 601, 501, 28, 28)) SetWindowRgn(h, region, TRUE);
        return 0;
    }
    case WM_COMMAND:
        if (gScanRunning.load()) return 0;
        switch (LOWORD(w)) {
        case ID_SETTINGS_MIGRATE: MigrateAndSaveCache(); return 0;
        case ID_SETTINGS_CLEAR: ClearAppCache(); return 0;
        case ID_SETTINGS_REFRESH_MISSING: RefreshMissingCoverFolder(); return 0;
        case ID_SETTINGS_UNINSTALL: UninstallFromSettings(); return 0;
        case ID_SETTINGS_CLOSE: DestroyWindow(h); return 0;
        }
        break;
    case WM_DRAWITEM:
        DrawOwnerButton(reinterpret_cast<const DRAWITEMSTRUCT*>(l));
        return TRUE;
    case WM_CTLCOLORSTATIC: {
        const UiPalette p = GetUiPalette();
        if (reinterpret_cast<HWND>(l) == gScanStatus) {
            SetTextColor(reinterpret_cast<HDC>(w), UiColorRef(p.secondary));
            SetBkColor(reinterpret_cast<HDC>(w), UiColorRef(p.window));
            SetBkMode(reinterpret_cast<HDC>(w), OPAQUE);
            return reinterpret_cast<LRESULT>(gWindowBrush);
        }
        break;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        LayoutSettingsControls(h, LOWORD(l), HIWORD(l));
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        PaintSettingsWindow(h, dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_NCHITTEST: {
        const LRESULT hit = DefWindowProcW(h, m, w, l);
        if (hit == HTCLIENT) {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ScreenToClient(h, &pt);
            if (pt.y < 68) return HTCAPTION;
        }
        return hit;
    }
    case WM_VC_SCAN_PROGRESS:
        if (gScanStatus) {
            std::wstring status = L"已检查 " + std::to_wstring((size_t)w) + L" 个视频，已刷新自定义封面 " + std::to_wstring((size_t)l) + L" 个……";
            SetWindowTextW(gScanStatus, status.c_str());
        }
        return 0;
    case WM_VC_SCAN_DONE: {
        std::unique_ptr<ScanResult> result((ScanResult*)l);
        gScanRunning.store(false);
        if (gScanProgress) { SendMessageW(gScanProgress, PBM_SETMARQUEE, FALSE, 0); ShowWindow(gScanProgress, SW_HIDE); }
        if (gScanStatus) ShowWindow(gScanStatus, SW_HIDE);
        SetScanUiLocked(false);
        if (gPreviewBtn) EnableWindow(gPreviewBtn, (!gFolderMode && !gVideo.empty()) ? TRUE : FALSE);
        if (gSaveBtn) EnableWindow(gSaveBtn, (gBitmap && gBitmap->GetLastStatus() == Ok) ? TRUE : FALSE);
        if (gBatchBtn) EnableWindow(gBatchBtn, (gFolderMode && gFolderVideoCount > 0) ? TRUE : FALSE);
        if (gScanButton) EnableWindow(gScanButton, TRUE);
        std::wstring report = L"检查完成。\r\n\r\n扫描视频：" + std::to_wstring(result->scanned) +
            L" 个\r\n匹配有效缓存并刷新自定义封面：" + std::to_wstring(result->refreshed) +
            L" 个\r\n没有匹配缓存、已请求恢复系统缩略图：" + std::to_wstring(result->nativeFallback) +
            L" 个\r\n\r\n本操作不会删除 JPG，也不会清理 Windows 全局缩略图缓存。";
        if (result->failed) report += L"\r\n\r\n部分文件或子目录无法读取，已跳过无法访问的内容。";
        MessageBoxW(gSettingsWindow, report.c_str(), L"刷新缩略图完成", MB_OK | (result->failed ? MB_ICONWARNING : MB_ICONINFORMATION));
        if (gMain) SetStatus(L"已完成所选目录的扫描和定向缩略图刷新。");
        return 0;
    }
    case WM_CLOSE: if (gScanRunning.load()) return 0; DestroyWindow(h); return 0;
    case WM_DESTROY:
        gSettingsWindow = nullptr;
        gSettingsCloseBtn = nullptr;
        gScanProgress = nullptr;
        gScanStatus = nullptr;
        gScanButton = nullptr;
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

void OpenSettingsWindow() {
    if (gSettingsWindow) { SetForegroundWindow(gSettingsWindow); return; }
    WNDCLASSW wc{}; wc.lpfnWndProc = SettingsProc; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"VideoCoverSettingsWindow"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.style = CS_DROPSHADOW;
    wc.hbrBackground = nullptr;
    RegisterClassW(&wc);
    gSettingsWindow = CreateWindowExW(WS_EX_DLGMODALFRAME, wc.lpszClassName, L"VideoCover 设置", WS_POPUP | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 600, 500, gMain, nullptr, wc.hInstance, nullptr);
    if (!gSettingsWindow) return;
    RECT owner{}, dlg{}; GetWindowRect(gMain, &owner); GetWindowRect(gSettingsWindow, &dlg);
    int x = owner.left + ((owner.right - owner.left) - (dlg.right - dlg.left)) / 2;
    int y = owner.top + ((owner.bottom - owner.top) - (dlg.bottom - dlg.top)) / 2;
    SetWindowPos(gSettingsWindow, HWND_TOP, x, y, 0, 0, SWP_NOSIZE);
    EnableWindow(gMain, FALSE); ShowWindow(gSettingsWindow, SW_SHOW); UpdateWindow(gSettingsWindow);
    MSG msg{};
    while (IsWindow(gSettingsWindow) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(gSettingsWindow, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnableWindow(gMain, TRUE); SetForegroundWindow(gMain);
}

static int CALLBACK CacheFolderPickerCallback(HWND dialog, UINT message, LPARAM, LPARAM data) {
    if (message == BFFM_INITIALIZED && data) {
        SendMessageW(dialog, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

static bool EnsureFirstRunCacheLocation() {
    if (vc_cache::IsCacheLocationConfirmed()) return true;

    const bool hasPrevious = vc_cache::HasSavedCacheDirectory();
    const fs::path previousDir = vc_cache::CacheDirectory();
    fs::path initialFolder = previousDir;
    std::error_code initialError;
    while (!initialFolder.empty() && !fs::exists(initialFolder, initialError)) {
        initialError.clear();
        const fs::path parent = initialFolder.parent_path();
        if (parent == initialFolder) break;
        initialFolder = parent;
    }
    const std::wstring initialPath = initialFolder.empty() ? std::wstring() : initialFolder.wstring();

    for (;;) {
        BROWSEINFOW bi{};
        bi.lpszTitle = hasPrevious
            ? L"首次启动：请选择封面缓存文件夹。选择原目录可继续使用原有封面；选择新目录不会应用旧封面。"
            : L"首次启动：请选择 VideoCover 封面缓存文件夹。选择后软件会自动记住此位置。";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
        bi.lpfn = CacheFolderPickerCallback;
        bi.lParam = reinterpret_cast<LPARAM>(initialPath.c_str());
        LPITEMIDLIST id = SHBrowseForFolderW(&bi);
        if (!id) {
            const int retry = MessageBoxW(nullptr,
                L"尚未设置封面缓存位置。是否重新选择？\r\n选择“否”将退出软件。",
                L"VideoCover - 缓存位置未设置", MB_YESNO | MB_ICONWARNING);
            if (retry == IDYES) continue;
            return false;
        }

        wchar_t path[32768]{};
        const bool gotPath = SHGetPathFromIDListW(id, path) != FALSE;
        CoTaskMemFree(id);
        if (!gotPath || !path[0]) {
            MessageBoxW(nullptr, L"无法读取所选文件夹，请重新选择。", L"VideoCover", MB_OK | MB_ICONWARNING);
            continue;
        }

        std::error_code ec;
        fs::path selectedDir(path);
        fs::create_directories(selectedDir, ec);
        if (ec || !fs::is_directory(selectedDir, ec) || ec) {
            MessageBoxW(nullptr, L"无法创建或访问所选文件夹，请检查路径和权限后重新选择。", L"VideoCover", MB_OK | MB_ICONERROR);
            continue;
        }

        if (!vc_cache::SetCacheDirectory(selectedDir) || !vc_cache::SetCacheLocationConfirmed()) {
            // Restore the previously saved path if writing the confirmation flag failed.
            if (hasPrevious) vc_cache::SetCacheDirectory(previousDir);
            MessageBoxW(nullptr, L"记录缓存位置失败，请重新选择。", L"VideoCover", MB_OK | MB_ICONERROR);
            continue;
        }

        // When a different directory is selected, only the old JPG metadata is
        // consulted to invalidate those specific Explorer items. The old image
        // data is not loaded, copied, or used by the new cache location.
        if (hasPrevious && !SameDirectoryPath(previousDir, selectedDir)) {
            const bool refreshed = RefreshOldCacheAfterSwitch(previousDir, selectedDir);
            if (!refreshed) {
                MessageBoxW(nullptr,
                    L"已切换到新缓存目录，旧目录中的封面不会再被读取或应用。\r\n部分旧视频的资源管理器缩略图未能自动刷新；如仍显示旧图，请在资源管理器中手动刷新对应文件夹。",
                    L"缓存位置已切换", MB_OK | MB_ICONINFORMATION);
            }
        }
        SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
        return true;
    }
}

void ChooseVideo() {
    wchar_t f[MAX_PATH]{};
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = gMain;
    ofn.lpstrFilter = L"视频文件\0*.mp4;*.mkv;*.avi;*.mov;*.wmv;*.flv;*.webm;*.m4v;*.ts;*.m2ts;*.mpeg;*.mpg;*.3gp;*.mts;*.vob;*.ogv;*.asf\0所有文件\0*.*\0";
    ofn.lpstrFile = f;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
    if (GetOpenFileNameW(&ofn)) {
        gVideo = f;
        gFolder.clear();
        gFolderMode = false;
        gFolderVideoCount = 0;
        ClearPreview();
        ShowWindow(gBatchBtn, SW_SHOW);
        ShowWindow(gProgress, SW_SHOW);
        EnableWindow(gBatchBtn, FALSE);
        SetWindowTextW(gPath, gVideo.c_str());
        SetWindowTextW(gInfo, VideoInfo(gVideo).c_str());
        EnableWindow(gPreviewBtn, TRUE);
        SetStatus(L"已选择单个视频。设置截取时间后即可生成预览");
        if(gChooseVideoBtn) InvalidateRect(gChooseVideoBtn,nullptr,FALSE);
        if(gChooseFolderBtn) InvalidateRect(gChooseFolderBtn,nullptr,FALSE);
        if(gMain) InvalidateRect(gMain,nullptr,FALSE);
    }
}

void ChooseFolder() {
    BROWSEINFOW bi{};
    bi.hwndOwner = gMain;
    bi.lpszTitle = L"选择视频文件夹";
    LPITEMIDLIST id = SHBrowseForFolderW(&bi);
    if (!id) return;

    wchar_t path[MAX_PATH]{};
    if (SHGetPathFromIDListW(id, path)) {
        gFolder = path;
        gVideo.clear();
        gFolderMode = true;
        gFolderVideoCount = 0;
        ClearPreview();
        EnableWindow(gPreviewBtn, FALSE);
        ShowWindow(gBatchBtn, SW_SHOW);
        ShowWindow(gProgress, SW_SHOW);
        SetWindowTextW(gPath, gFolder.c_str());

        size_t count = 0;
        long double total = 0;
        std::error_code ec;
        for (fs::recursive_directory_iterator it(gFolder, fs::directory_options::skip_permission_denied, ec), end;
             it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            if (it->is_regular_file(ec) && IsVideo(it->path())) {
                ++count;
                total += it->file_size(ec);
                ec.clear();
            }
        }
        gFolderVideoCount = count;
        EnableWindow(gBatchBtn, count > 0 ? TRUE : FALSE);

        wchar_t info[512];
        swprintf_s(info,
            L"文件夹：%s\r\n视频文件数量：%zu 个\r\n视频总大小：%.2f GB\r\n\r\n统计范围：包含所有子文件夹\r\n\r\n截取时间：使用左侧时间框，统一应用于所选文件夹及全部子文件夹",
            gFolder.c_str(), count, (double)(total / 1024 / 1024 / 1024));
        SetWindowTextW(gInfo, info);
        SetStatus(count > 0
            ? L"文件夹扫描完成。已找到视频，可以批量生成封面"
            : L"文件夹扫描完成，没有找到支持的视频文件");
        if(gChooseVideoBtn) InvalidateRect(gChooseVideoBtn,nullptr,FALSE);
        if(gChooseFolderBtn) InvalidateRect(gChooseFolderBtn,nullptr,FALSE);
        if(gMain) InvalidateRect(gMain,nullptr,FALSE);
    }
    CoTaskMemFree(id);
}

LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        gMain = h;
        UpdateUiBrushes();
        gEditFont = CreateUiControlFont(12, false);
        gTimeFont = CreateUiControlFont(14, true);
        gStatusFont = CreateUiControlFont(12, false);

        gThemeBtn = CreateOwnerButton(h, L"", ID_THEME_TOGGLE, RectF(0, 0, 34, 34));
        gChooseVideoBtn = CreateOwnerButton(h, L"选择单个视频…", 101, RectF(0, 0, 100, 38));
        gChooseFolderBtn = CreateOwnerButton(h, L"选择文件夹…", 102, RectF(0, 0, 100, 38));
        gPath = CreateWindowW(L"EDIT", L"尚未选择文件",
                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_READONLY,
                              0, 0, 100, 24, h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(103)),
                              GetModuleHandleW(nullptr), nullptr);
        if (gPath && gEditFont) SendMessageW(gPath, WM_SETFONT, reinterpret_cast<WPARAM>(gEditFont), TRUE);

        gTime = CreateWindowW(L"EDIT", L"5.000",
                              WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
                              0, 0, 100, 30, h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(104)),
                              GetModuleHandleW(nullptr), nullptr);
        if (gTime && gTimeFont) SendMessageW(gTime, WM_SETFONT, reinterpret_cast<WPARAM>(gTimeFont), TRUE);
        if (gTime) SendMessageW(gTime, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(2, 2));

        gPreviewBtn = CreateOwnerButton(h, L"生成预览", 105, RectF(0, 0, 96, 38));
        for (int i = 0; i < 4; ++i) {
            gQuickTimeBtns[i] = CreateOwnerButton(h, kQuickTimeLabels[i], ID_QUICK_TIME_FIRST + i, RectF(0, 0, 30, 20));
        }

        gInfo = CreateWindowW(L"EDIT",
                              L"选择单个视频后显示文件大小、时长、分辨率、帧率、格式和编码。\r\n\r\n选择文件夹后显示视频数量及总大小。",
                              WS_CHILD | ES_MULTILINE | ES_READONLY, 0, 0, 10, 10, h,
                              reinterpret_cast<HMENU>(static_cast<INT_PTR>(107)),
                              GetModuleHandleW(nullptr), nullptr);

        gPreview = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 100, 100, h,
                                 reinterpret_cast<HMENU>(static_cast<INT_PTR>(108)),
                                 GetModuleHandleW(nullptr), nullptr);
        if (gPreview) SetWindowLongPtrW(gPreview, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(PreviewProc));

        gSaveBtn = CreateOwnerButton(h, L"保存封面", 106, RectF(0, 0, 120, 40));
        EnableWindow(gSaveBtn, FALSE);
        gBatchBtn = CreateOwnerButton(h, L"批量生成封面", 112, RectF(0, 0, 122, 38));
        EnableWindow(gBatchBtn, FALSE);

        gProgress = CreateWindowW(PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, 0, 0, 100, 8, h,
                                  reinterpret_cast<HMENU>(static_cast<INT_PTR>(113)),
                                  GetModuleHandleW(nullptr), nullptr);
        InstallModernProgress(gProgress);
        SendMessageW(gProgress, PBM_SETRANGE32, 0, 100);
        SendMessageW(gProgress, PBM_SETPOS, 0, 0);

        gSettingsButton = CreateOwnerButton(h, L"设置", 114, RectF(0, 0, 80, 34));
        gStatus = CreateWindowW(L"STATIC", L"就绪  ·  请选择单个视频或文件夹", WS_CHILD | WS_VISIBLE,
                                0, 0, 100, 24, h, reinterpret_cast<HMENU>(static_cast<INT_PTR>(109)),
                                GetModuleHandleW(nullptr), nullptr);
        if (gStatus && gStatusFont) SendMessageW(gStatus, WM_SETFONT, reinterpret_cast<WPARAM>(gStatusFont), TRUE);
        gCopyBtn = CreateOwnerButton(h, L"复制错误", 110, RectF(0, 0, 96, 26));
        LayoutMainControls();
        HideCopyError();
        EnableWindow(gPreviewBtn, FALSE);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        const HWND child = reinterpret_cast<HWND>(l);
        const UiPalette p = GetUiPalette();
        if (child == gPath || child == gStatus) {
            SetTextColor(reinterpret_cast<HDC>(w), UiColorRef(child == gPath ? p.secondary : p.secondary));
            SetBkColor(reinterpret_cast<HDC>(w), UiColorRef(p.window));
            SetBkMode(reinterpret_cast<HDC>(w), OPAQUE);
            return reinterpret_cast<LRESULT>(gWindowBrush);
        }
        SetBkMode(reinterpret_cast<HDC>(w), TRANSPARENT);
        return reinterpret_cast<LRESULT>(GetStockObject(NULL_BRUSH));
    }
    case WM_CTLCOLOREDIT: {
        const UiPalette p = GetUiPalette();
        SetTextColor(reinterpret_cast<HDC>(w), UiColorRef(p.text));
        SetBkColor(reinterpret_cast<HDC>(w), UiColorRef(p.window));
        SetBkMode(reinterpret_cast<HDC>(w), OPAQUE);
        return reinterpret_cast<LRESULT>(gWindowBrush);
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        LayoutMainControls();
        InvalidateRect(h, nullptr, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(h, &ps);
        RECT client{};
        GetClientRect(h, &client);
        const int width = client.right - client.left;
        const int height = client.bottom - client.top;
        HDC bufferDc = CreateCompatibleDC(dc);
        HBITMAP bufferBitmap = bufferDc ? CreateCompatibleBitmap(dc, width, height) : nullptr;
        if (bufferDc && bufferBitmap) {
            const HGDIOBJ previous = SelectObject(bufferDc, bufferBitmap);
            PaintMainWindow(h, bufferDc);
            BitBlt(dc, 0, 0, width, height, bufferDc, 0, 0, SRCCOPY);
            SelectObject(bufferDc, previous);
            DeleteObject(bufferBitmap);
            DeleteDC(bufferDc);
        } else {
            if (bufferBitmap) DeleteObject(bufferBitmap);
            if (bufferDc) DeleteDC(bufferDc);
            PaintMainWindow(h, dc);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_DRAWITEM:
        DrawOwnerButton(reinterpret_cast<const DRAWITEMSTRUCT*>(l));
        return TRUE;
    case WM_COMMAND:
        if (gScanRunning.load() || gGenerationRunning) return 0;
        switch (LOWORD(w)) {
        case 101: ChooseVideo(); break;
        case 102: ChooseFolder(); break;
        case 105: RefreshPreview(); break;
        case 110: CopyErrorToClipboard(); break;
        case 112: BatchGenerate(); break;
        case 114: OpenSettingsWindow(); break;
        case ID_THEME_TOGGLE:
            gDarkTheme = !gDarkTheme;
            UpdateUiBrushes();
            RedrawWindow(h, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
            break;
        case 104:
            if (HIWORD(w) == EN_CHANGE) RefreshQuickTimeButtons();
            break;
        case ID_QUICK_TIME_FIRST:
            SetWindowTextW(gTime, kQuickTimeValues[0]);
            RefreshQuickTimeButtons();
            SetFocus(gTime);
            break;
        case ID_QUICK_TIME_FIRST + 1:
            SetWindowTextW(gTime, kQuickTimeValues[1]);
            RefreshQuickTimeButtons();
            SetFocus(gTime);
            break;
        case ID_QUICK_TIME_FIRST + 2:
            SetWindowTextW(gTime, kQuickTimeValues[2]);
            RefreshQuickTimeButtons();
            SetFocus(gTime);
            break;
        case ID_QUICK_TIME_FIRST + 3:
            SetWindowTextW(gTime, kQuickTimeValues[3]);
            RefreshQuickTimeButtons();
            SetFocus(gTime);
            break;
        case 106:
            if (gFolderMode || gVideo.empty()) { SetStatus(L"请先选择单个视频"); break; }
            if (gPreviewFile.empty() || !fs::exists(gPreviewFile)) { RefreshPreview(); }
            if (!gPreviewFile.empty() && fs::exists(gPreviewFile)) {
                GenerationUiLock saveUiLock(false);
                try {
                    fs::path dest = vc_cache::CoverPathForVideo(fs::path(gVideo));
                    if (dest.empty()) { SetStatus(L"保存失败：无法确定本机封面缓存目录"); break; }
                    std::error_code ec;
                    fs::create_directories(dest.parent_path(), ec);
                    if (ec) { SetStatus(L"保存失败：无法创建封面缓存目录"); break; }
                    fs::path temp = dest.parent_path() /
                        (dest.stem().wstring() + L"_new_" + std::to_wstring(GetCurrentProcessId()) + L".jpg");
                    fs::remove(temp, ec);
                    if (!SaveCompressedJpeg(gPreviewFile, temp.wstring())) {
                        fs::remove(temp, ec);
                        SetStatus(L"保存失败：封面图片压缩失败");
                        break;
                    }
                    if (!vc_cache::RecordSourceVideo(temp, fs::path(gVideo))) {
                        fs::remove(temp, ec);
                        SetStatus(L"保存失败：无法将来源信息写入 JPG 元数据，原封面未更改");
                        break;
                    }
                    if (!MoveFileExW(temp.c_str(), dest.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                        DWORD e = GetLastError();
                        fs::remove(temp, ec);
                        SetStatus(L"保存失败，Windows 错误码：" + std::to_wstring(e));
                        break;
                    }
                    NotifyVideoThumbnailChanged(gVideo);
                    SetStatus(L"自定义封面已保存到本机缓存（最长边 320 像素，JPEG 质量 60），原视频未修改");
                } catch (...) {
                    SetStatus(L"保存失败：缓存写入出现异常");
                }
            }
            break;
        }
        return 0;
    case WM_DESTROY:
        gBitmap.reset();
        if (gWindowBrush) { DeleteObject(gWindowBrush); gWindowBrush = nullptr; }
        if (gSurfaceBrush) { DeleteObject(gSurfaceBrush); gSurfaceBrush = nullptr; }
        if (gEditFont) { DeleteObject(gEditFont); gEditFont = nullptr; }
        if (gTimeFont) { DeleteObject(gTimeFont); gTimeFont = nullptr; }
        if (gStatusFont) { DeleteObject(gStatusFont); gStatusFont = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    GdiplusStartupInput gi;
    GdiplusStartup(&gGdiToken, &gi, nullptr);
    LoadLogoAsset();
    if (!EnsureFirstRunCacheLocation()) {
        if (gLogoIcon) DestroyIcon(gLogoIcon);
        gLogoBitmap.reset();
        GdiplusShutdown(gGdiToken);
        return 0;
    }
    EnsureShellExtensionRegistered();
    if (!fs::exists(FindTool(L"ffmpeg.exe")) || !fs::exists(FindTool(L"ffprobe.exe"))) {
        MessageBoxW(nullptr,
            L"没有找到 FFmpeg 或 FFprobe。\n请确认软件目录下 tools 文件夹中包含 ffmpeg.exe 和 ffprobe.exe。",
            L"VideoCover - 缺少视频工具", MB_OK | MB_ICONWARNING);
    }
    INITCOMMONCONTROLSEX ic{ sizeof(ic), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS };
    InitCommonControlsEx(&ic);

    WNDCLASSW wc{};
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = L"VideoCoverWindow";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hIcon = gLogoIcon;
    wc.hbrBackground = nullptr;
    RegisterClassW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    RECT windowRect{ 0, 0, 1020, 745 };
    AdjustWindowRectEx(&windowRect, style, FALSE, 0);
    const int windowWidth = windowRect.right - windowRect.left;
    const int windowHeight = windowRect.bottom - windowRect.top;
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int workWidth = static_cast<int>(work.right - work.left);
    const int workHeight = static_cast<int>(work.bottom - work.top);
    const int x = static_cast<int>(work.left) + (std::max)(0, (workWidth - windowWidth) / 2);
    const int y = static_cast<int>(work.top) + (std::max)(0, (workHeight - windowHeight) / 2);
    HWND h = CreateWindowW(wc.lpszClassName, L"VideoCover - 视频封面工具", style, x, y, windowWidth, windowHeight,
                           nullptr, nullptr, inst, nullptr);
    if (gLogoIcon && h) {
        SendMessageW(h, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(gLogoIcon));
        SendMessageW(h, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(gLogoIcon));
    }
    ShowWindow(h, show);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (gLogoIcon) { DestroyIcon(gLogoIcon); gLogoIcon = nullptr; }
    gLogoBitmap.reset();
    GdiplusShutdown(gGdiToken);
    return 0;
}
